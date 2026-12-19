#!/usr/bin/env python3
"""Work on an SOS2 PC from this computer over its passwordless Telnet and FTP
(docs/x64.md, "Remote work"): Shell commands, files to and from /data, and
trial starts of a new system. The PC is "dell" in /etc/hosts unless --host
names another; --qemu reaches make x64-run's (tools/run_qemu.py --remote).
Standard library only.

  sos2_remote.py shell 'ls /data' 'df'    Shell commands, one after another
  sos2_remote.py put FILE /data/NAME       a file to the PC (FTP sees no /tmp)
  sos2_remote.py get /data/NAME FILE       a file from it
  sos2_remote.py log [prev]                this start's boot log, or the last's
  sos2_remote.py wait                      until the PC answers again
  sos2_remote.py restart                   restart it and wait for it
  sos2_remote.py test [UPDATE] [MINUTES]   try a system update: send it, start
                                           it for MINUTES (10), wait, show its log
  sos2_remote.py keep                      install the system on trial
  sos2_remote.py loader [FILE]             replace SOS2's UEFI loader
"""
import argparse
import ftplib
import re
import socket
import sys
import time
from pathlib import Path

import run_qemu

ROOT = Path(__file__).resolve().parent.parent
UPDATE = ROOT / 'build/x64-install/sos2-x64.update'
LOADER = ROOT / 'build/pc-x64/SOS2X64.EFI'
TELNET, FTP = run_qemu.TELNET['PORT'], run_qemu.FILE_SERVER['PORT']
RESTART_S = 15  # no PC, or QEMU, is back sooner
TAIL = 4096  # the end of the output where a prompt or until is looked for
IAC, DONT, DO, WONT, WILL, SB, SE = 255, 254, 253, 252, 251, 250, 240
# Shell's prompt: the working directory, "> ", in white.
PROMPT = re.compile(rb'(?:^|\n)(/[^\n]*)> $')
ANSI = re.compile(rb'\x1b(?:\[[0-9;?]*[A-Za-z]|[78])')


class Telnet:
    """One Shell over Telnet: the PC answers one connection at a time."""

    def __init__(self, host, timeout=30):
        self.sock = socket.create_connection((host, TELNET), timeout=timeout)
        # A PC that restarts sends nothing, so probe a silent connection:
        # it fails within about 20 s once the PC is gone.
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)
        for option, value in (('TCP_KEEPIDLE', 10), ('TCP_KEEPINTVL', 3), ('TCP_KEEPCNT', 3)):
            if hasattr(socket, option):
                self.sock.setsockopt(socket.IPPROTO_TCP, getattr(socket, option), value)
        self.pending = b''
        self.until_prompt(timeout)

    def close(self):
        self.sock.close()

    def chunk(self):
        data = self.sock.recv(65536)
        if not data:
            raise EOFError('the PC closed the connection')
        out = bytearray()
        data = self.pending + data
        self.pending = b''
        i = 0
        while i < len(data):
            c = data[i]
            if c != IAC:
                out.append(c)
                i += 1
                continue
            if i + 1 >= len(data):
                self.pending = data[i:]
                break
            verb = data[i + 1]
            if verb in (WILL, WONT, DO, DONT):
                if i + 2 >= len(data):
                    self.pending = data[i:]
                    break
                i += 3  # The server's offer suits a dumb client as it is.
            elif verb == SB:
                end = data.find(bytes([IAC, SE]), i)
                if end < 0:
                    self.pending = data[i:]
                    break
                i = end + 2
            elif verb == IAC:
                out.append(IAC)
                i += 2
            else:
                i += 2
        return bytes(out)

    def until_prompt(self, timeout, until=None):
        """Text up to Shell's prompt, or up to until, which nothing follows."""
        text = bytearray()
        deadline = time.monotonic() + timeout
        while True:
            tail = clean(text[-TAIL:])
            if PROMPT.search(tail) or (until and until in tail):
                return clean(text)
            left = deadline - time.monotonic()
            if left <= 0:
                raise TimeoutError('no Shell prompt')
            self.sock.settimeout(left)
            text += self.chunk()

    def run(self, command, timeout, until=None):
        """The command's output, without its echo and the next prompt (or
        up to until); None when the PC closed the connection."""
        self.sock.sendall(command.encode() + b'\r')
        try:
            text = self.until_prompt(timeout, until)
        except EOFError:
            return None
        prompt = PROMPT.search(text)
        if prompt:
            text = text[:prompt.start()] + (b'\n' if text[prompt.start():prompt.start() + 1] == b'\n' else b'')
        # A long command can wrap across several terminal rows. Only remove
        # them when they spell out the entire command, including spaces.
        echo = command.encode()
        start = 0
        while (end := text.find(b'\n', start)) >= 0 and echo.startswith(text[start:end]):
            echo = echo[end - start:]
            start = end + 1
            if not echo:
                text = text[start:]
                break
        return text.decode('ascii', 'replace')


def clean(text):
    # Returning from the full-screen editor clears the screen and homes the
    # cursor. Keep the prompt separate from the editor's last status line.
    text = text.replace(b'\x1b[2J\x1b[H', b'\n')
    text = ANSI.sub(b'', text).replace(b'\r', b'')
    out = bytearray()
    for c in text:
        if c == 8:
            if out:
                out.pop()
        else:
            out.append(c)
    return bytes(out)


def up(host):
    """FTP greets: a connection alone proves nothing behind a forwarder
    such as QEMU's, and a Telnet one would start a Shell."""
    try:
        with socket.create_connection((host, FTP), timeout=3) as s:
            return s.recv(3) == b'220'
    except OSError:
        return False


def wait_up(host, limit):
    deadline = time.monotonic() + limit
    while time.monotonic() < deadline:
        if up(host):
            return True
        time.sleep(1)
    return False


def shell(host, commands):
    session = Telnet(host)
    try:
        for command in commands:
            output = session.run(command, 600)
            if output is None:
                return None
            sys.stdout.write(output)
            sys.stdout.flush()
        return True
    finally:
        session.close()


def ftp(host):
    connection = ftplib.FTP()
    connection.connect(host, FTP, timeout=60)
    connection.login('sos2', '')
    return connection


def put(host, local, remote):
    with ftp(host) as connection, open(local, 'rb') as f:
        connection.storbinary(f'STOR {remote}', f, blocksize=65536)


def get(host, remote, local):
    with ftp(host) as connection, open(local, 'wb') as f:
        connection.retrbinary(f'RETR {remote}', f.write, blocksize=65536)


def restart_and_wait(host, command, limit):
    """Run a command that restarts the PC, then wait for it to answer.
    Shell says "Restarting", but the restart can overtake those words on
    Wi-Fi, so a connection that dies is a restart too; a prompt soon after
    "Restarting" is a failed one."""
    session = Telnet(host)
    output = None
    try:
        output = session.run(command, 900, until=b'Restarting\n')
        if output is None:
            print('(the connection ended)')
        else:
            sys.stdout.write(output)
            if 'Restarting' not in output:
                return False
            more = session.until_prompt(5)
            sys.stdout.write(PROMPT.sub(b'', more).decode('ascii', 'replace'))
            return False
    except (OSError, EOFError) as error:
        if output is None:
            print(f'(the connection ended: {error})')
    finally:
        session.close()
    print('restarting...', flush=True)
    time.sleep(RESTART_S)
    if not wait_up(host, limit):
        print(f'the PC did not come back within {limit} s', file=sys.stderr)
        return False
    return True


def main():
    global TELNET, FTP
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--host', default='dell')
    parser.add_argument('--qemu', action='store_true',
                        help="this computer's forwards to QEMU (run_qemu.py --remote)")
    parser.add_argument('--telnet-port', type=int, default=TELNET)
    parser.add_argument('--ftp-port', type=int, default=FTP)
    parser.add_argument('--wait', type=int, default=300, help='seconds to wait for a restart')
    parser.add_argument('action')
    parser.add_argument('arguments', nargs='*')
    args = parser.parse_args()
    TELNET, FTP = args.telnet_port, args.ftp_port
    host = args.host
    if args.qemu:
        host, TELNET, FTP = '127.0.0.1', run_qemu.TELNET_PORT, run_qemu.FILES_PORT
    a, rest = args.action, args.arguments
    if a == 'shell' and rest:
        return 0 if shell(host, rest) else 1
    if a == 'put' and len(rest) == 2:
        put(host, rest[0], rest[1])
        return 0
    if a == 'get' and len(rest) == 2:
        get(host, rest[0], rest[1])
        return 0
    if a == 'log' and rest in ([], ['prev']):
        return 0 if shell(host, ['log' + (' prev' if rest else '')]) else 1
    if a == 'wait' and not rest:
        return 0 if wait_up(host, args.wait) else 1
    if a == 'restart' and not rest:
        return 0 if restart_and_wait(host, 'restart', args.wait) else 1
    if a == 'keep' and not rest:
        return 0 if shell(host, ['keep']) else 1
    if a == 'loader' and len(rest) <= 1:
        put(host, rest[0] if rest else LOADER, '/data/SOS2X64.EFI')
        return 0 if shell(host, ['loader /data/SOS2X64.EFI', 'rm /data/SOS2X64.EFI']) else 1
    if a == 'test' and len(rest) <= 2:
        update = rest[0] if rest else UPDATE
        print(f'sending {update}', flush=True)
        put(host, update, '/data/trial.update')
        if not restart_and_wait(host, ' '.join(['try /data/trial.update', *rest[1:]]), args.wait):
            return 1
        return 0 if shell(host, ['log', 'rm /data/trial.update']) else 1
    parser.print_usage(sys.stderr)
    return 2


if __name__ == '__main__':
    sys.exit(main())
