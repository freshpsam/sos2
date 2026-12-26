"""Work on an SOS2 device over its passwordless Telnet and FTP services."""
import argparse
import contextlib
import ftplib
import os
from pathlib import Path
import re
import socket
import sys
import time

from tools import qemu
from tools.host import ROOT

UPDATE = ROOT/'build/x64-install/sos2-x64.update'
TRIAL = '/data/trial.update'
REBOOT_S = 15  # no PC, or QEMU, is back sooner
TAIL = 4096  # the end of the output where a prompt or until is looked for
# Telnet's commands after IAC (255): WILL to DONT with an option,
# a subnegotiation to its IAC SE, and others; IAC twice is that byte itself.
IAC = b'\xff'
COMMAND = re.compile(rb'\xff(?:[\xfb-\xfe].|\xfa.*?\xff\xf0|[^\xfa-\xfe])', re.S)
# Shell's prompt: the working directory, "> ", in white.
PROMPT = re.compile(rb'(?:^|\n)(/[^\n]*)> $')
ANSI = re.compile(rb'\x1b(?:\[[0-9;?]*[A-Za-z]|[78])')


def clean(text):
    """Text as a terminal without colours shows it."""
    # Returning from the full-screen editor clears the screen and homes the
    # cursor. Keep the prompt separate from the editor's last status line.
    out = bytearray()
    for c in ANSI.sub(b'', text.replace(b'\x1b[2J\x1b[H', b'\n')).replace(b'\r', b''):
        if c != 8:
            out.append(c)
        elif out:
            out.pop()
    return bytes(out)


class Session:
    """One Shell over Telnet: a device answers one connection at a time."""

    def __init__(self, address, timeout=30):
        self.socket = socket.create_connection(address, timeout=timeout)
        # A reboot can leave the connection silent. Probe it so it fails
        # within about 20 s once the device is gone.
        self.socket.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)
        for option, value in (('TCP_KEEPIDLE', 10), ('TCP_KEEPINTVL', 3), ('TCP_KEEPCNT', 3)):
            if hasattr(socket, option):
                self.socket.setsockopt(socket.IPPROTO_TCP, getattr(socket, option), value)
        self.pending = b''
        self.until_prompt(timeout)

    def close(self):
        self.socket.close()

    def receive(self):
        """The next output, without Telnet's commands: the server's offers suit a dumb client."""
        data = self.socket.recv(65536)
        if not data:
            raise EOFError('the device closed the connection')
        data, self.pending = self.pending + data, b''
        out, at = b'', 0
        while (start := data.find(IAC, at)) >= 0:
            out += data[at:start]
            command = COMMAND.match(data, start)
            if not command:
                self.pending = data[start:]
                return out
            out += IAC if command[0] == IAC + IAC else b''
            at = command.end()
        return out + data[at:]

    def until_prompt(self, timeout, until=None):
        """Text up to Shell's prompt, or up to until, which nothing follows."""
        text, deadline = b'', time.monotonic() + timeout
        while True:
            tail = clean(text[-TAIL:])
            if PROMPT.search(tail) or (until and until in tail):
                return clean(text)
            left = deadline - time.monotonic()
            if left <= 0:
                raise TimeoutError('no Shell prompt')
            self.socket.settimeout(left)
            text += self.receive()

    def run(self, command, timeout=600, until=None):
        """Print a command's output, up to the next prompt or until, and return it;
        raises EOFError when the device closes the connection."""
        self.socket.sendall(command.encode() + b'\r')
        text = self.until_prompt(timeout, until)
        if prompt := PROMPT.search(text):
            text = text[:prompt.start()] + (b'\n' if text[prompt.start()] == ord('\n') else b'')
        # A long command can wrap across several terminal rows. Only remove
        # them when they spell out the entire command, including spaces.
        echo, start = command.encode(), 0
        while (end := text.find(b'\n', start)) >= 0 and echo.startswith(text[start:end]):
            echo, start = echo[end - start:], end + 1
            if not echo:
                text = text[start:]
                break
        text = text.decode('ascii', 'replace')
        print(text, end='', flush=True)
        return text

    def on_trial(self):
        """Whether the system that runs is on trial."""
        return self.run('kernel', 60).partition('\n')[0].endswith(' (trial)')


class Device:
    def __init__(self, host, telnet_port, ftp_port, wait):
        self.host, self.telnet_port, self.ftp_port, self.limit = host, telnet_port, ftp_port, wait

    def session(self):
        return contextlib.closing(Session((self.host, self.telnet_port)))

    def ftp(self):
        connection = ftplib.FTP()
        connection.connect(self.host, self.ftp_port, timeout=60)
        connection.login('sos2', '')
        return connection

    def up(self):
        """FTP greets: a connection alone proves nothing behind a forwarder
        such as QEMU's, and a Telnet one would start a Shell."""
        try:
            with socket.create_connection((self.host, self.ftp_port), timeout=3) as connection:
                return connection.recv(3) == b'220'
        except OSError:
            return False

    def restart(self, command):
        """Run a command that reboots the device, then wait for it to answer.
        The connection can drop before Shell's "Rebooting" reaches us over
        Wi-Fi. A prompt after "Rebooting" means the reboot failed."""
        rebooting = False
        with self.session() as session:
            try:
                rebooting = 'Rebooting' in session.run(command, 900, until=b'Rebooting\n')
                if rebooting:
                    print(PROMPT.sub(b'', session.until_prompt(5)).decode('ascii', 'replace'), end='')
                return False
            except (OSError, EOFError) as error:
                if not rebooting:
                    print(f'(the connection ended: {error})')
        print(f'Waiting for {self.host} to come back...', flush=True)
        time.sleep(REBOOT_S)
        if wait(self):
            return True
        print(f'{self.host} did not come back within {self.limit} s', file=sys.stderr)
        return False


def shell(device, commands):
    """run commands in one Shell"""
    # A prompt means Shell finished the command, even when it failed.
    with device.session() as session:
        for command in commands:
            session.run(command)
    return True


def put(device, file, name):
    """copy a file to the device, to /data/... (FTP sees no /tmp)"""
    with device.ftp() as connection, open(file, 'rb') as source:
        connection.storbinary(f'STOR {name}', source, blocksize=65536)
    return True


def get(device, name, file):
    """copy a file from the device"""
    data = bytearray()
    with device.ftp() as connection:
        connection.retrbinary(f'RETR {name}', data.extend, blocksize=65536)
    Path(file).write_bytes(data)  # only once all of it has come
    return True


def log(device, previous):
    """show the current or previous boot's log (PC)"""
    return shell(device, ['log prev' if previous else 'log'])


def wait(device):
    """wait until the device answers"""
    deadline = time.monotonic() + device.limit
    while time.monotonic() < deadline:
        if device.up():
            return True
        time.sleep(1)
    return False


def reboot(device):
    """restart the device and wait for it"""
    return device.restart('reboot')


def test(device, update, minutes):
    """try an update (default x64's) for MINUTES (default 10), then show the log on a PC;
    fails if the trial is not running then"""
    path, pc = update
    name = send(device, path, 'trial')
    if not device.restart(f'kernel {name} {minutes}'):
        if device.up():
            with device.ftp() as connection:
                connection.delete(name)
        else:
            print(f'Once {device.host} is back, remove {name} in Shell', file=sys.stderr)
        return False
    # Keep the uploaded update under a fixed name while the trial is active
    # so `keep` can pass it to Shell's `kernel FILE` command.
    with device.session() as session:
        trial = session.on_trial()
        with device.ftp() as connection:
            if trial:
                connection.rename(name, TRIAL)
            else:
                connection.delete(name)
        if pc:
            session.run('log' if trial else 'log prev')
    if not trial:
        print(f'{device.host} runs its installed system: the trial did not start or has ended', file=sys.stderr)
    return trial


def keep(device, update):
    """install the system on trial, from its update file if not the one that test sent"""
    with device.session() as session:
        if not session.on_trial():
            print('No active trial to keep', file=sys.stderr)
            return False
        name = send(device, update[0], 'keep') if update else TRIAL
        kept = 'Kept; this system is installed' in session.run(f'kernel {name}').splitlines()
        if kept or update:
            session.run(f'rm {name}')
    return kept


def send(device, path, prefix):
    name = f'/data/{prefix}-{os.urandom(4).hex()}.update'
    print(f'sending {path} to {device.host} as {name}', flush=True)
    put(device, path, name)
    return name


def update_file(path):
    """An argument's update file, and whether it is a PC's."""
    with open(path, 'rb') as file:
        header = file.read(32)
    if len(header) != 32 or header[:8] != b'SOS2UPDT':
        raise argparse.ArgumentTypeError('needs a system .update file')
    return path, header[16:32].rstrip(b'\0') == b'x64'


def duration(minutes):
    if not 1 <= int(minutes) <= 1440:
        raise argparse.ArgumentTypeError('a trial lasts 1 to 1440 minutes')
    return int(minutes)


def main():
    parser = argparse.ArgumentParser(prog='python3 -m tools.remote', description=__doc__)
    parser.add_argument('--host', default='dell', help='the device (default %(default)s)')
    parser.add_argument('--qemu', action='store_true', help='QEMU on this computer, run with --remote')
    parser.add_argument('--telnet-port', type=int, default=qemu.TELNET, metavar='PORT')
    parser.add_argument('--ftp-port', type=int, default=qemu.FTP, metavar='PORT')
    parser.add_argument('--wait', type=int, default=300, metavar='SECONDS',
                        help='how long a restart may take (default %(default)s)')
    actions = parser.add_subparsers(required=True, metavar='ACTION')

    def add(function, **arguments):
        action = actions.add_parser(function.__name__, help=function.__doc__, description=function.__doc__)
        action.set_defaults(function=function)
        for name, options in arguments.items():
            action.add_argument(name, metavar=name.upper(), **options)

    add(shell, commands={'nargs': '+'})
    add(put, file={}, name={})
    add(get, name={}, file={})
    add(log, previous={'nargs': '?', 'choices': ['prev']})
    add(wait)
    add(reboot)
    add(test, update={'nargs': '?', 'type': update_file, 'default': str(UPDATE)},
        minutes={'nargs': '?', 'type': duration, 'default': 10})
    add(keep, update={'nargs': '?', 'type': update_file})
    try:
        args = vars(parser.parse_args())
        ports = args.pop('telnet_port'), args.pop('ftp_port')
        device = Device(args.pop('host'), *ports, args.pop('wait'))
        if args.pop('qemu'):
            device = Device('127.0.0.1', qemu.REMOTE[qemu.TELNET], qemu.REMOTE[qemu.FTP], device.limit)
        return 0 if args.pop('function')(device, **args) else 1
    except ftplib.all_errors as error:  # OSError and EOFError among them
        parser.exit(1, f'{error}\n')


if __name__ == '__main__':
    sys.exit(main())
