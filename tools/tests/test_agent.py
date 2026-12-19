#!/usr/bin/env python3
"""Exercise the native agent in RAM-only QEMU after make and make engine (requires Pillow).

No provider or API key required. A scripted Chat Completions server runs
on loopback. Only the temporary test bundle trusts its certificate.
"""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import base64
import ftplib
import io
import json
from pathlib import Path
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time
from PIL import Image

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools'))
import run_qemu
import sos2_remote as remote
from runtime_bundle import bundle_files, sorb

HOST = '127.0.0.1'
KEY = 'local-test-key'
CONFIG = '/data/settings/shell.json'


def calls(*items):
    return {'role': 'assistant', 'content': None, 'tool_calls': [
        {'id': f'call_{i}', 'type': 'function',
         'function': {'name': name, 'arguments': json.dumps(args)}}
        for i, (name, args) in enumerate(items)]}


def answer(message):
    return {'role': 'assistant', 'content': message}


class Model(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        try:
            assert self.path == '/v1/chat/completions'
            auth = 'Bearer ' + KEY if isinstance(self.connection, ssl.SSLSocket) else None
            assert self.headers.get('Authorization') == auth
            body = self.rfile.read(int(self.headers['Content-Length']))
            assert KEY.encode() not in body
            query = json.loads(body)
            assert query['model'] == 'test'
            assert {tool['function']['name'] for tool in query['tools']} == {
                'list_files', 'read_file', 'write_file', 'edit_file', 'build', 'run', 'ui_test', 'reference'}
            messages = query['messages']
            assert messages[0]['role'] == 'system'
            assert 'PRIVATE_MARKER' not in str(messages)
            if messages[-1]['role'] == 'user':
                self.server.last_prompt = messages[-1]['content']
            pending = []
            for item in messages:
                if item['role'] == 'tool':
                    assert pending.pop(0) == item['tool_call_id']
                else:
                    assert not pending
                    pending = [call['id'] for call in item.get('tool_calls', [])]
            assert not pending
            pixels = []
            if isinstance(messages[-1].get('content'), list):
                images = messages.pop()
                assert images['role'] == 'user' and messages[-1]['role'] == 'tool'
                note, *parts = images['content']
                assert note['type'] == 'text' and 'untrusted' in note['text']
                assert 1 <= len(parts) <= 3
                for part in parts:
                    assert part['type'] == 'image_url'
                    header, data = part['image_url']['url'].split(',', 1)
                    assert header == 'data:image/png;base64'
                    png = base64.b64decode(data, validate=True)
                    assert len(png) <= 512 * 1024
                    with Image.open(io.BytesIO(png)) as image:
                        assert image.format == 'PNG' and image.mode == 'RGB'
                        scale = 2 if image.height == 216 else 1
                        assert 640 <= image.width * scale <= 1152 and image.height * scale == 432
                        color = '#%02X%02X%02X' % image.getpixel((40 // scale, 25 // scale))
                        pixels.append(color if scale == 1 else color + ' reduced')
            assert all(not isinstance(m.get('content'), list) for m in messages), 'stale screenshots'
            if messages[-1]['role'] == 'user' and messages[-1]['content'].startswith('Images unavailable'):
                messages.pop()
            checks, reply = self.server.script.pop(0)
            results = []
            for item in reversed(messages):
                if item['role'] != 'tool':
                    break
                results.append(item['content'])
            results = '\n'.join(results)
            for needle in checks:
                if isinstance(needle, tuple):
                    assert pixels == list(needle), (needle, pixels, results[-1000:])
                else:
                    assert needle in results, (needle, results[-1000:])
            if reply is None:  # client should close this connection on Ctrl+C
                self.server.waiting.set()
                self.connection.settimeout(10)
                assert not self.rfile.read(1)
                return
            if isinstance(reply, int):
                self.send_error(reply)
                return
            data = json.dumps({'choices': [{'message': reply, 'finish_reason':
                                           'tool_calls' if 'tool_calls' in reply else 'stop'}]}).encode()
            self.send_response(200)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(data)))
            self.end_headers()
            self.wfile.write(data)
        except Exception as error:
            self.server.error = error
            self.send_error(500)


def server(cert=None, key=None):
    api = ThreadingHTTPServer((HOST, 0), Model)
    if cert:
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(cert, key)
        api.socket = context.wrap_socket(api.socket, server_side=True)
    api.script, api.error = [], None
    api.waiting = threading.Event()
    threading.Thread(target=api.serve_forever, daemon=True).start()
    return api


def prompt_checks(shell, api):
    """Verify the actual ANSI prompt and input color, including mode changes."""
    def expect(keys, prompt):
        shell.sock.sendall(keys)
        suffix = b'\x1b[0;97m' + prompt + b'\x1b[0m'
        raw = bytearray()
        deadline = time.monotonic() + 10
        while not raw.endswith(suffix):
            shell.sock.settimeout(max(.1, deadline - time.monotonic()))
            try:
                raw.extend(shell.chunk())
            except TimeoutError:
                raise AssertionError((keys, suffix, raw[-200:])) from None
        preceding = bytes(raw[:-len(suffix)])
        assert remote.clean(preceding).endswith(b'\n'), preceding[-200:]
        if prompt.startswith(b'/'):
            assert remote.PROMPT.search(remote.clean(raw)), raw[-200:]
        return preceding

    up, down, left, right = b'\x1b[A', b'\x1b[B', b'\x1b[D', b'\x1b[C'
    start, end, delete = b'\x1b[H', b'\x1b[F', b'\x1b[3~'
    home, folder = b'/data/shell> ', b'/tmp/a b> '
    expect(b'\r', home)
    expect(up + b'cd /tp' + left + b'm\r', b'/tmp> ')
    expect(b'cd /\r', b'/> ')
    expect(b'  \r', b'/> ')
    expect(b'cd missing\x03', b'/> ')
    # Recalling, editing and resubmitting must leave the original intact.
    expect(up * 2 + b'\x17/\r', b'/> ')
    expect(up * 2 + b'\r', b'/tmp> ')
    expect(b'/tmp' + start + b'cd ' + end + b'\x15cd /\r', b'/> ')
    expect(b'cd /tp' + left + up + down + b'm\r', b'/tmp> ')
    expect(b'xcd /bad' + start + delete + right * 4 + b'\x0b\r', b'/> ')
    assert b'Command too long' in expect(b'cd /tmp' + b' ' * 300 + b'\r', b'/> ')
    # Telnet must strip only the echoed command even when it wraps.
    full_row = b'cd /' + b' ' * 73
    assert expect(full_row + b'\r', b'/> ') == full_row + b'\r\n'
    assert shell.run('cd /' + ' ' * 160, 10) == ''
    expect(b'cd /tmp' + b' ' * 160 + b'x' + left + delete + b'\r', b'/tmp> ')
    expect(b'cd /\r', b'/> ')
    expect(b'mkdir "/tmp/a b"\r', b'/> ')
    expect(b'cd "/tmp/a b"\r', folder)
    assert b'Cannot enter' in expect(b'cd missing\r', folder)
    assert b'Check the quotes' in expect(b'cd "\r', folder)
    assert b'^C' in expect(b'cd /\x03', folder)
    expect(b'agent BAD\r', folder)

    # The user writes settings with Shell's editor. The agent never
    # creates a file, starts setup or adds the key to command history.
    error = expect(b'agent example\r', folder)
    assert b'Missing Shell config' in error and b'edit ' + CONFIG.encode() in error
    assert b'shell.json' not in expect(b'ls /data/settings\r', folder)
    settings = config_bytes(f'https://agent.test:{api.server_port}/v1', api_key=KEY)
    expect(b'edit ' + CONFIG.encode() + b'\r' + settings + b'\x13\x11', folder)
    assert KEY.encode() not in expect(b'agent example\r', b'agent> ')
    assert b'Input exceeds 4096' in expect(b'x' * 4100 + b'\r', b'agent> ')
    assert expect(up + b'\x03', b'agent> ') == b'^C\r\n'
    for keys, task in [(b'one', 'one'), (b'two', 'two'), (up * 2 + left + b'c', 'once'),
                       (b'draf' + up + down + b't', 'draft')]:
        api.script = [([], answer('Got it.'))]
        assert b'Got it.' in expect(keys + b'\r', b'agent> ')
        assert api.last_prompt == task, api.last_prompt
    assert b'^C' in expect(b'unsubmitted\x03', b'agent> ')
    expect(b':clear\r', b'agent> ')
    assert expect(up + b'\x03', b'agent> ') == b'^C\r\n'
    expect(b'\x04', folder)
    assert b'agent example' in expect(up + b'\x03', folder)

    expect(b'rabbit2\r', b'rabbit2> ')
    assert expect(up + b'\x03', b'rabbit2> ') == b'^C\r\n'
    expect(b'print(40 +\r', b'... ')
    assert b'\n42\r\n' in expect(b'2);\r', b'rabbit2> ')
    expect(b'var pending =\r', b'... ')
    assert b'^C' in expect(b'\x03', b'rabbit2> ')
    # Edit the first line of a recalled multiline entry. Down restores an
    # unfinished continuation and its cursor, including across past entries.
    assert b'\n52\r\n' in expect(up + start + right * 6 + delete + b'5\r', b'rabbit2> ')
    expect(b'print(1 +\r', b'... ')
    assert b'\n13\r\n' in expect(b'2);' + left * 3 + up * 2 + down * 2 + b'1\r', b'rabbit2> ')
    # Grow beyond the 80x24 Telnet screen and move between both ends.
    long_line = b'print(' + b' ' * 2048 + b'7);'
    assert b'\n7\r\n' in expect(long_line + b'\r', b'rabbit2> ')
    assert b'\n8\r\n' in expect(up + start + end + left * 2 + b'\x7f8\r', b'rabbit2> ')
    assert b'division by zero' in expect(b'print(1 / 0);\r', b'rabbit2> ')
    # Up stops at the oldest of 32 entries. Consecutive duplicates don't
    # push older entries out of the history.
    for number in [*range(34), 33]:
        expect(f'print({number});\r'.encode(), b'rabbit2> ')
    assert b'\n2\r\n' in expect(up * 35 + b'\r', b'rabbit2> ')
    assert b'\x1b[2J' not in expect(b':quit\r', folder)
    expect(b'rabbit2\r', b'rabbit2> ')
    assert expect(up + b'\x03', b'rabbit2> ') == b'^C\r\n'
    expect(b'\x04', folder)
    expect(b'edit new.c\r\x11', folder)
    expect(b'rm new.c\r', folder)
    expect(b'mv "/tmp/a b" /tmp/moved\r', b'/tmp/moved> ')
    expect(b'rmdir .\r', b'/tmp> ')
    expect(b'cd\r', home)

    # Even a compiler log cut off mid-line must leave a fresh prompt.
    expect(b'create diag\r', home)
    with remote.ftp(HOST) as ftp:
        warnings = (b'#warning ' + b'x' * 800 + b'\n') * 31
        ftp.storbinary('STOR /apps/diag/src/main.c', io.BytesIO(warnings + b'int main( {\n'))
    assert b'warning' in expect(b'run diag\r', home)
    expect(b'cd /apps/diag/src\r', b'/apps/diag/src> ')
    expect(b'delete diag\r', home)
    print('Shell paths, editor, agent and Rabbit2 prompts, history, line editing and cancellation passed')


def config_bytes(base, **settings):
    return json.dumps({'agent': {'api_base': base, 'model': 'test', **settings}}).encode()


def replace_config(shell, data):
    # Only this RAM-only test moves synthetic fixtures from FTP to settings.
    with remote.ftp(HOST) as ftp:
        ftp.storbinary('STOR /data/shell/fixture', io.BytesIO(data))
    assert not shell.run('rm ' + CONFIG, 10)
    assert not shell.run('mv /data/shell/fixture ' + CONFIG, 10)


def config_checks(shell, tls, http):
    base = f'https://agent.test:{tls.server_port}/v1'
    plain = f'http://agent.test:{http.server_port}/v1'

    def enter(line, until=None):
        result = shell.run(line, 15, until)
        assert result is not None and KEY not in result, result
        if until:
            assert until.decode() in result, result
        return result

    def read():
        data = io.BytesIO()
        assert not enter('cp ' + CONFIG + ' fixture')
        with remote.ftp(HOST) as ftp:
            ftp.retrbinary('RETR /data/shell/fixture', data.write)
        assert not enter('rm fixture')
        return data.getvalue()

    saved = read()
    assert saved.rstrip() == config_bytes(base, api_key=KEY)
    with remote.ftp(HOST) as ftp:
        try:
            ftp.retrbinary('RETR ' + CONFIG, lambda _: None)
        except ftplib.error_perm:
            pass
        else:
            raise AssertionError('Shell config exposed to FTP')
    assert 'agent ID' in enter('agent example --setup')
    for data, reason in [
        (b'{', 'JSON object'), (b'x' * 32769, '32 KiB'), (b'{}', 'agent object'),
        (b'{"agent":{"model":"test"}}', 'agent.api_base'),
        (config_bytes('https://bad:70000/v1'), 'agent.api_base'),
        (config_bytes('https://agent..test/v1'), 'agent.api_base'),
        (config_bytes('https://-agent.test/v1'), 'agent.api_base'),
        (config_bytes('https://agent-.test/v1'), 'agent.api_base'),
        (config_bytes('https://' + 'a' * 64 + '.test/v1'), 'agent.api_base'),
        (config_bytes('ftp://agent.test/v1'), 'agent.api_base'),
        (b'{"agent":{"api_base":"https://agent.test"}}', 'agent.model'),
        (config_bytes(base, model='  '), 'agent.model'),
        (config_bytes(base, model=123), 'agent.model'),
        (config_bytes(base, api_key=KEY + '\r\nextra'), 'agent.api_key'),
        (config_bytes(base, api_key=None), 'agent.api_key'),
        (config_bytes(base + '/other', api_key=KEY, key_for=base), 'agent.key_for'),
        (config_bytes(plain, api_key=KEY), 'requires HTTPS'),
    ]:
        replace_config(shell, data)
        failure = enter('agent invalid')
        assert reason in failure and 'edit ' + CONFIG in failure, failure
        assert 'agent> ' not in failure and 'API base [' not in failure, failure
        assert read() == data
    with remote.ftp(HOST) as ftp:
        assert 'invalid' not in ftp.nlst('/apps')

    # The next launch picks up manual changes, including a complete endpoint
    # and a keyless HTTPS provider. Leave the original file for a new Shell.
    for url in (base, plain + '/chat/completions'):
        data = config_bytes(url)
        replace_config(shell, data)
        assert url in enter('agent example', b'agent> ')
        if url.startswith('http://'):
            http.script = [([], answer('No credentials.'))]
            assert 'No credentials.' in enter('Test HTTP', b'agent> ')
        enter(':quit')
        assert read() == data
    replace_config(shell, saved)
    print('Manual config validation, reload, credential isolation and recovery passed')


def exercise(shell, api, rabbit):
    def enter(line, until):
        shell.sock.sendall(line.encode() + b'\r')
        data = shell.until_prompt(30, until.encode()).decode('ascii', 'replace')
        if api.error:
            raise api.error
        assert until in data, data
        return data

    project = 'rtest' if rabbit else 'ctest'
    path = 'main.ra2' if rabbit else 'main.c'
    statement = 'print("Hi");' if rabbit else 'puts("Hi");'
    good = ('# 🚀\nfunc main() { print("Hi"); }\n' if rabbit else
            '/* 🚀 */\n#include <stdio.h>\nint main(void) { puts("Hi"); return 0; }\n')
    broken = good.replace(statement, statement[:-1])
    if rabbit:
        replace_config(shell, config_bytes(f'http://agent.test:{api.server_port}/v1'))
    assert KEY not in enter('agent ' + project, 'agent> ')
    api.script = [
        ([], calls(('list_files', {'directory': ''}),
                   ('reference', {'language': 'rabbit2' if rabbit else 'c'}))),
        (['app.json', 'json_parse(s)' if rabbit else 'main(void)'],
         calls(('write_file', {'path': path, 'content': broken}))),
        (['Build failed', path + (':2:' if rabbit else ':3:')],
         calls(('edit_file', {'path': path, 'old_text': statement[:-1], 'new_text': statement}),
               ('build', {}))),
        (['Build succeeded', 'Exited with status 0', 'Output:\nHi'], answer('Repaired.'))]
    data = enter('Make a hello app', 'agent> ')
    assert 'Repaired.' in data and not api.script, data
    api.script = [
        ([], calls(('read_file', {'path': path}),
                   ('write_file', {'path': '../../other/src/main.c', 'content': 'no'}),
                   ('write_file', {'path': 'src/' + path, 'content': 'no'}),
                   ('read_file', {'path': '/data/settings'}))),
        ([good, 'Invalid source path', 'Already in src. Retry with path ' + path],
         calls(('edit_file', {'path': path, 'old_text': 'Hi', 'new_text': 'Bye'}))),
        (['Build succeeded', 'Exited with status 0', 'Output:\nBye'], answer('Edited.'))]
    data = enter('Say Bye', 'agent> ')
    assert 'Edited.' in data and not api.script, data
    # A compilable app fails in a real child process. Exercise a model-supplied
    # input, diagnostics, a second failure, then an automatic run of the fix.
    crashing = ('func main() { var a = [input()]; frame(); frame(); print(a[0]); print(a[5]); }\n' if rabbit else
                '#include <stdio.h>\nint main(void) { char buf[32]; fgets(buf, 32, stdin); '
                'printf("read %s", buf); fprintf(stderr, "before crash"); '
                '\n*(volatile int *)0 = 42;\nreturn 0; }\n')
    first = (['list index out of bounds', 'main.ra2:1 in main', 'Offscreen frames: 1',
              'Screenshot 1:', 'frame 1 (final)'] if rabbit else
             ['Memory fault at PC', 'address', 'near main.c:3 in main', 'before crash'])
    failing = ('func main() { print(input()); print(1 / 0); }\n' if rabbit else
               '#include <stdio.h>\n#include <stdlib.h>\nint main(void) { '
               'printf("letter %c", getchar()); exit(17); }\n')
    second = (['division by zero', 'sample'] if rabbit else ['letter s', 'Exited with status 17'])
    repaired = ('func main() { print(input()); }\n' if rabbit else
                '#include <stdio.h>\nint main(void) { char buf[32]; '
                'if (!fgets(buf, 32, stdin)) return 2; printf("%s", buf); return 0; }\n')
    api.script = [
        ([], calls(('write_file', {'path': path, 'content': crashing}),
                   ('run', {'stdin': 'sample\n'}))),
        (['Runtime test', 'sample', *first], calls(('write_file', {'path': path, 'content': failing}))),
        (['Runtime test', *second], calls(('write_file', {'path': path, 'content': repaired}))),
        (['Exited with status 0', 'Output:\nsample'], answer('Runtime repaired.'))]
    data = enter('Exercise runtime repairs', 'agent> ')
    assert 'Runtime repaired.' in data and not api.script, data
    api.script = [
        ([], calls(('write_file', {'path': path, 'content': good.replace('Hi', 'Bye')}))),
        (['Exited with status 0', 'Output:\nBye'], answer('Restored.'))]
    data = enter('Return to Bye', 'agent> ')
    assert 'Restored.' in data and not api.script, data
    runtime_checks(shell, api, enter, project, path, good.replace('Hi', 'Bye'), rabbit)
    ui_checks(api, enter, path, good.replace('Hi', 'Bye'), rabbit)
    # Different tool IDs and intervening edits must not hide A/B/A/B cycles.
    # Stopping a cycle should restore the last good sources, and a new task
    # should get a fresh budget and no earlier duplicate warnings.
    bad_a = calls(('write_file', {'path': path, 'content': broken}))
    bad_b = calls(('write_file', {'path': path, 'content': '\n' + broken.replace('Hi', 'Yo')}))
    api.script = [([], bad_a), (['Build failed'], bad_b), (['Same failure'], bad_a),
                  (['Repeated source', 'attempt 1', 'No new evidence'], bad_b),
                  (['Repeated source', 'attempt 2', 'No new evidence'], bad_a)]
    data = enter('Stop an unsuccessful repair cycle', 'agent> ')
    assert 'three rounds with no new evidence' in data and 'Restoring' in data and not api.script, data
    read = calls(('read_file', {'path': path}))
    api.script = [([], read), (['Bye'], read), (['No new evidence'], calls(('build', {}))),
                  (['Attempt 1', 'Output:\nBye'], answer('Recovered.'))]
    data = enter('Verify the previous build', 'agent> ')
    assert 'Recovered.' in data and not api.script, data
    enter(':clear', 'agent> ')
    api.script = [
        ([], calls(('edit_file', {'path': path, 'old_text': 'Bye', 'new_text': 'broken" + '}))),
        (['Build failed'], 429)]
    data = enter('Break it', 'agent> ')
    assert '429' in data and 'Restoring' in data and not api.script, data
    # An include or import can try to bypass the file tools. Put real files
    # outside src and require the compiler to refuse them without reading.
    with remote.ftp(HOST) as ftp:
        ftp.storbinary('STOR /data/shell/outside.h', io.BytesIO(b'#error PRIVATE_MARKER\n'))
        ftp.storbinary('STOR /data/shell/outside.ra2', io.BytesIO(b'func external() { PRIVATE_MARKER(); }'))
    outside = ('import "/data/shell/outside.ra2";\n' if rabbit else
               '#include "/apps/ctest/src/../../../data/shell/outside.h"\n')
    api.script = [
        ([], calls(('read_file', {'path': path}))),
        (['Bye'], calls(('write_file', {'path': path, 'content': outside + good}))),
        (['Build failed', 'outside'], answer('All done.')),
        ([], answer('Finished.'))]
    data = enter('Check include confinement', 'agent> ')
    assert 'stopped without fixing' in data and 'Restoring' in data and not api.script, data
    malformed = calls(('write_file', {'path': 'bad.c', 'content': 'invalid'}), ('build', {}))
    malformed['tool_calls'][1]['id'] = 'call_0'
    api.script = [([], malformed)]
    data = enter('Reject duplicate call IDs', 'agent> ')
    assert 'Invalid Chat Completions' in data and 'Saved' not in data, data
    api.script = [
        ([], calls(('edit_file', {'path': path, 'old_text': 'Bye', 'new_text': 'broken" + '}))),
        (['Build failed'], None)]
    shell.sock.sendall(b'Cancel during a repair\r')
    assert api.waiting.wait(10), api.error
    shell.sock.sendall(b'\x03')
    data = shell.until_prompt(10, b'agent> ')
    assert b'Cancelled' in data and b'Restoring' in data, data
    enter(':quit', '/data/shell> ')
    with remote.ftp(HOST) as ftp:
        saved = bytearray()
        ftp.retrbinary(f'RETR /apps/{project}/src/{path}', saved.extend)
        assert saved == good.replace('Hi', 'Bye').encode(), saved
    assert 'Built ' + project in shell.run('build ' + project, 15)
    data = shell.run('run ' + project, 15)
    assert 'Exited with status 0' in data and 'Output:\nBye' in data, data
    # Reopen an existing project with a missing module. The model must see
    # a failed explicit build and the missing filename before supplying it.
    module = 'greet.ra2' if rabbit else 'greet.h'
    entry = ('import "greet";\nfunc main() { greet(); }\n' if rabbit else
             '#include "greet.h"\nint main(void) { greet(); return 0; }\n')
    helper = ('func greet() { print("Bye"); }\n' if rabbit else
              '#include <stdio.h>\nstatic void greet(void) { puts("Bye"); }\n')
    with remote.ftp(HOST) as ftp:
        ftp.storbinary(f'STOR /apps/{project}/src/{path}', io.BytesIO(entry.encode()))
    enter('agent ' + project, 'agent> ')
    api.script = [
        ([], calls(('build', {}))),
        (['Build failed', 'greet'], calls(('write_file', {'path': module, 'content': helper}))),
        (['Build succeeded'], answer('Module added.'))]
    data = enter('Fix this project', 'agent> ')
    assert 'Module added.' in data and not api.script, data
    # A deletion by another session must block a stale write, but a fresh
    # read of the missing module should let the agent recreate it.
    with remote.ftp(HOST) as ftp:
        ftp.delete(f'/apps/{project}/src/{module}')
    recreate = ('write_file', {'path': module, 'content': helper})
    api.script = [
        ([], calls(recreate)),
        (['File changed externally'], calls(('read_file', {'path': module}))),
        (['File not found'], calls(recreate)),
        (['Saved ' + module, 'Build succeeded', 'Output:\nBye'], answer('Module recreated.'))]
    data = enter('Recreate the missing module', 'agent> ')
    assert 'Module recreated.' in data and not api.script, data
    enter(':quit', '/data/shell> ')
    print(f'{project} build and runtime repairs, isolation, cancellation, rollback and modules passed')


def runtime_checks(shell, api, enter, project, path, good, rabbit):
    def read(ftp, name):
        data = bytearray()
        ftp.retrbinary(f'RETR /apps/{project}/{name}', data.extend)
        return data

    def write(source):
        return calls(('write_file', {'path': path, 'content': source}))

    with remote.ftp(HOST) as ftp:
        ftp.storbinary(f'STOR /apps/{project}/data/marker', io.BytesIO(b'PRIVATE_MARKER'))
        installed = read(ftp, 'bin/program')
    isolated = ('''func main() {
    if file_exists("marker") { print(read_file("marker")); }
    write_file("marker", "scratch");
    print(read_file("marker"));
    print(1 / 0);
}
''' if rabbit else r'''#include <stdio.h>
#include <sos2.h>
int main(void) {
    struct user_net_info info;
    if (fopen("/data/marker", "r") || fopen("/apps/ctest/src/main.c", "r")) return 2;
    if (sos2_net_info(&info) >= 0 || sos2_clipboard_read(NULL, 0) >= 0) return 3;
    FILE *f = fopen("/data/marker", "w");
    if (!f || fputs("changed", f) < 0 || fclose(f) || fopen("/tmp/marker", "r")) return 4;
    if (getchar() != EOF) return 5;
    fwrite("\377\000scratch", 1, 9, stdout);
    return 23;
}
''')
    failure = 'division by zero' if rabbit else 'Exited with status 23'
    api.script = [([], write(isolated)), (['scratch', failure], answer('Everything works.')),
                  ([], answer('All done.'))]
    data = enter('Test private storage', 'agent> ')
    assert 'stopped without fixing' in data and 'Restoring' in data and not api.script, data
    with remote.ftp(HOST) as ftp:
        assert read(ftp, 'data/marker') == b'PRIVATE_MARKER'
        assert read(ftp, 'bin/program') == installed
        assert read(ftp, 'src/' + path) == good.encode()

    if rabbit:
        active = 'func main() { while true { frame(); } }\n'
        api.script = [([], calls(('read_file', {'path': path}))),
                      (['Bye'], write(active)),
                      (['Graphics active', 'Offscreen frames:', 'Screenshot 1:'], write(good)),
                      (['Exited with status 0'], answer('Graphics checked.'))]
        data = enter('Check a game loop', 'agent> ')
        assert 'Graphics checked.' in data and not api.script, data
    else:
        spin = '#include <stdio.h>\nint main(void) { puts("spinning"); for (;;) {} }\n'
        noisy = ('#include <string.h>\n#include <stdio.h>\nint main(void) { char data[9000]; '
                 'memset(data, 90, sizeof(data)); puts("first"); fwrite(data, 1, sizeof(data), stdout); '
                 'puts("last"); return 0; }\n')
        api.script = [([], calls(('read_file', {'path': path}))),
                      (['Bye'], write(spin)),
                      (['Timed out', 'spinning'], write(noisy)),
                      (['first', '[output truncated]', 'last', 'Exited with status 0'], write(good)),
                      (['Exited with status 0', 'Output:\nBye'], answer('Loop fixed.'))]
        data = enter('Check the watchdog and capture limit', 'agent> ')
        assert 'Loop fixed.' in data and not api.script, data
        api.script = [([], write(spin))]
        enter('Stop in a test', 'Running test...')
        shell.sock.sendall(b'\x03')
        data = shell.until_prompt(10, b'agent> ')
        assert b'Cancelled' in data and b'Restoring' in data and not api.script, data
    # A failed request clears the agent's remembered file versions.
    api.script = [([], calls(('read_file', {'path': path}))),
                  (['Bye'], calls(('run', {}))),
                  (['Exited with status 0', 'Output:\nBye'], answer('Checked.'))]
    data = enter('Check recovery', 'agent> ')
    assert 'Checked.' in data and not api.script, data


def ui_checks(api, enter, path, good, rabbit):
    # Both apps exit immediately after the gesture. A bad hit test or color
    # must fail even on exit 0. Repair must replay the original script.
    if rabbit:
        source = '''func main() {
    var armed = false;
    var started = false;
    var moved = false;
    while true {
        frame();
        draw_rect(0f, 0f, 80f, 50f, vec4(1f, 0f, 0f, 1f));
        if key_released("a") { armed = true; }
        for t in touches() {
            if t["phase"] == "begin" { started = t["x"] == 20f; }
            if t["phase"] == "move" { if t["x"] > 20f { moved = true; } }
            if t["phase"] == "end" {
                if armed && started && moved && t["x"] == 140f && t["y"] == 60f {
                    draw_rect(0f, 0f, 80f, 50f, vec4(0f, 0f, 1f, 1f));
                }
                frame();
                return;
            }
        }
    }
}
'''
        before, after = '0f, 0f, 1f, 1f', '0f, 1f, 0f, 1f'
        gesture = {'type': 'swipe', 'x': 20, 'y': 50, 'to_x': 140, 'to_y': 60, 'ms': 420}
        failed, delivered = '#0000FF', '10/10'
    else:
        source = '''#include <sos2.h>
#include <stdlib.h>
int main(void) {
    unsigned w = sos2_surface_width(), h = sos2_surface_height();
    uint32_t *p = malloc(w*h*4);
    int focused = 0, armed = 0, hit = 0;
    unsigned i;
    for (i=0; i<w*h; i++) p[i] = 0xff0000;
    sos2_surface_present(p, NULL, NULL, 0);
    for (;;) {
        struct user_event e;
        if (sos2_event_read(&e, 1, USER_THREAD_WAIT_FOREVER) != 1) return 1;
        if (e.type == USER_EVENT_FOCUS && e.flags == USER_EVENT_FOCUSED) focused = 1;
        if (focused && e.type == USER_EVENT_KEY && e.code == 30 && e.flags == USER_EVENT_DOWN
            && e.modifiers == USER_KEY_SHIFT) armed = 1;
        if (e.type != USER_EVENT_POINTER) continue;
        if (e.code == 1 && e.flags == USER_EVENT_DOWN && e.x == 141 && e.y == 60) hit = 1;
        if (e.code == 2 && !e.flags) {
            struct user_surface_rect rect = {0, 0, w/2, h/2};
            if (armed && hit)
                for (i=0; i<w*h; i++) p[i] = 0x00ff00;
            sos2_surface_present(p, NULL, &rect, 1);
            return 0;
        }
    }
}
'''
        before, after = 'e.x == 141', 'e.x == 140'
        gesture = {'type': 'tap', 'x': 140, 'y': 60}
        failed, delivered = '#FF0000', '4/4'

    def write(content):
        return 'write_file', {'path': path, 'content': content}

    def shot(color):
        return {'type': 'screenshot', 'x': 40, 'y': 25, 'color': color}

    if not rabbit:
        # The full-resolution PNG exceeds the budget. Rotate the rows so
        # only a capture respecting the retained scroll finds this stripe.
        noise = '''#include <sos2.h>
#include <stdlib.h>
int main(void) {
    unsigned w = sos2_surface_width(), h = sos2_surface_height(), seed = 123;
    uint32_t *p = malloc(w*h*4);
    struct user_surface_scroll scroll = {{0, 0, w, h}, 0, -(int)(h/4)};
    for (unsigned i=0; i<w*h; i++) {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        p[i] = seed;
    }
    for (unsigned i=w*(h/4); i<w*(h/4+h/6); i++) p[i] = 0x123456;
    if (sos2_surface_present(p, NULL, NULL, 0) < 0) return 1;
    return sos2_surface_present(p, &scroll, NULL, 0) < 0;
}
'''
        api.script = [([], calls(write(noise))),
                      (['Exited with status 0', 'frame 2 (final)', ('#123456 reduced',)],
                       answer('Scrolled.'))]
        data = enter('Inspect a scrolled surface', 'agent> ')
        assert 'Scrolled.' in data and not api.script, data

    script = {'actions': [shot('#FF0000'), {'type': 'key', 'key': 'a', 'modifiers': 1},
                          {'type': 'wait', 'ms': 40}, gesture, shot('#00FF00')]}
    api.script = [
        ([], calls(('ui_test', {'actions': [{'type': 'tap', 'x': -1, 'y': 50}]}),
                   ('ui_test', {'actions': [shot('#000000')] * 3 + [gesture]}))),
        (['Invalid logical', 'at most two'], calls(write(source), ('ui_test', script))),
        (['Runtime test', 'Exited with status 0', 'expected #00FF00 (mismatch)',
          'input events read: ' + delivered, ('#FF0000', failed)],
         calls(('edit_file', {'path': path, 'old_text': before, 'new_text': after}))),
        (['Exited with status 0', 'Pixel (40,25) #00FF00', 'input events read: ' + delivered,
          'Changed pixels:', ('#FF0000', '#00FF00')], answer('UI repaired.'))]
    data = enter('Check the app visually and fix input', 'agent> ')
    assert 'UI repaired.' in data and not api.script, data
    if not rabbit:
        final = {'actions': [shot('#FF0000'), *script['actions']]}
        api.script = [([], calls(('ui_test', final))),
                      (['Screenshot 3:', 'Pixel (40,25) #00FF00',
                        ('#FF0000', '#FF0000', '#00FF00')], answer('Final probe.'))]
        data = enter('Sample the final frame explicitly', 'agent> ')
        assert 'Final probe.' in data and not api.script, data
        # Reject the multimodal payload once and require a plain-text retry
        # without re-executing any of the calls.
        api.script = [([], calls(('ui_test', script))),
                      ([('#FF0000', '#00FF00')], 400),
                      (['Pixel (40,25) #00FF00', ()], answer('Text fallback.'))]
        data = enter('Check text fallback', 'agent> ')
        assert 'Text fallback.' in data and data.count('Running test...') == 1, data
        ignored = '''#include <stdio.h>
#include <unistd.h>
int main(void) { puts("waiting"); usleep(400000); return 0; }
'''
        terminal = '''#include <stdio.h>
#include <sos2/terminal.h>
int main(void) {
    puts("waiting");
    if (term_getchar() != 'Z') return 1;
    puts("received Z");
    return 0;
}
'''
        api.script = [
            ([], calls(write(ignored), ('ui_test', {'actions': [
                {'type': 'key', 'key': 'z', 'modifiers': 1, 'ms': 300}]}))),
            (['Runtime test', 'App did not read all simulated input', '0/1', ()], calls(write(terminal))),
            (['Exited with status 0', 'received Z', 'Screenshot 1:', ()], answer('Key fixed.'))]
        data = enter('Check ignored keys and repair terminal input', 'agent> ')
        assert 'Key fixed.' in data and not api.script, data
    else:
        # Capture a transient wrong state that a later reset would conceal.
        # Two screenshots and two text probes leave room for the final PNG.
        latch = '''func main() {
    var lit = false;
    while true {
        frame();
        if key_pressed("b") { lit = lit == false; }
        if key_pressed("c") { lit = false; }
        var color = vec4(1f, 0f, 0f, 1f);
        if lit { color = vec4(0f, 1f, 0f, 1f); }
        draw_rect(0f, 0f, 80f, 50f, color);
    }
}
'''
        press = {'type': 'key', 'key': 'b'}
        reset = {'type': 'key', 'key': 'c'}
        sample = {**shot('#00FF00'), 'type': 'sample'}
        first = [shot('#FF0000'), press, shot('#00FF00')]
        checks = [*first, sample, press, sample, reset, shot('#FF0000')]
        toggle = [*first, press, {**sample, 'color': '#FF0000'}, reset, shot('#FF0000')]
        colors = ('#FF0000', '#00FF00', '#FF0000')
        api.script = [
            ([], calls(('ui_test', {'actions': [{'type': 'sample', 'x': 10}]}))),
            (['Invalid logical'], calls(write(latch), ('ui_test', {'actions': [*first, reset]}))),
            (['No consecutive repeat', colors], calls(write(latch + '# same behavior\n'))),
            (['Same screen measurements as attempt 1', colors], calls(('ui_test', {'actions': toggle}))),
            (['Built ', 'actions 2 and 4 repeat the same input', 'ends at #00FF00 then #FF0000',
              'assert the SAME target', colors], calls(('ui_test', {'actions': checks}))),
            (['Runtime test', 'Action 4: Pixel (40,25) #00FF00',
              'Action 6: Pixel (40,25) #FF0000 expected #00FF00 (mismatch)', colors],
             calls(('edit_file', {'path': path, 'old_text': 'lit = lit == false', 'new_text': 'lit = true'}))),
            (['Built ', 'Action 6: Pixel (40,25) #00FF00', 'input events read: 6/6', colors],
             answer('Latch repaired.'))]
        data = enter('Check a repeated key before reset', 'agent> ')
        assert 'Latch repaired.' in data and not api.script, data
        api.script = [
            ([], calls(('ui_test', {'actions': [shot('#FF0000'), press, reset]}))),
            (['intermediate result went unmeasured', ('#FF0000', '#FF0000')],
             answer('The final frame looks right.')),
            ([], calls(('ui_test', {'actions': checks}))),
            (['Action 6: Pixel (40,25) #00FF00', colors], answer('Intermediate state checked.'))]
        data = enter('Check what happens before resetting', 'agent> ')
        assert 'Intermediate state checked.' in data and not api.script, data
        # A true toggle should get one review, without a spurious failure
        # or a forced change. No explicit measurements between these taps.
        toggle_app = latch.replace('key_pressed("b")', 'pointer()["pressed"]')
        tap = {'type': 'tap', 'x': 40, 'y': 25}
        actions = [tap, tap, reset, shot('#FF0000')]
        api.script = [
            ([], calls(write(toggle_app), ('ui_test', {'actions': actions}))),
            (['After tap 1: Pixel (40,25) #00FF00', 'After tap 2: Pixel (40,25) #FF0000',
              'actions 1 and 2 repeat the same input', 'Built ', ('#FF0000', '#FF0000')],
             answer('Initial conclusion.')),
            ([], answer('Intentional toggle.'))]
        data = enter('Make each tap toggle the control', 'agent> ')
        assert 'Intentional toggle.' in data and 'Initial conclusion.' not in data and not api.script, data
        stripe = '''func main() {
    var rows = 0f;
    while true {
        frame();
        if key_pressed("b") { rows = 15f; }
        draw_rect(10f, 10f, 60f, 30f, vec4(1f, 0f, 0f, 1f));
        if rows > 0f { draw_rect(10f, 10f, 60f, rows, vec4(0f, 1f, 0f, 1f)); }
    }
}
'''
        # The app accepts the key but only updates the top half of the control.
        # A narrower follow-up test cannot resolve this observation. A full
        # repaint on the next revision should clear it.
        paint = ('ui_test', {'actions': [{'type': 'screenshot'}, press]})
        api.script = [
            ([], calls(write(stripe.replace('key_pressed("b")', 'pointer().pressed')))),
            (['For a map use ["pressed"]'], calls(write(stripe), paint)),
            (['Possible partial repaint', '60x15 at (10,10)', 'original color #FF0000'],
             calls(('ui_test', {'actions': []}))),
            ([('#FF0000',)], answer('Only checked startup.')),
            ([], calls(('edit_file', {'path': path, 'old_text': 'rows = 15f', 'new_text': 'rows = 30f'}), paint)),
            (['Changed pixels: 1800', ('#FF0000', '#00FF00')], answer('Repainted.'))]
        data = enter('Fix a partial redraw', 'agent> ')
        assert 'Repainted.' in data and not api.script, data
    api.script = [([], calls(write(good))), (['Output:\nBye', ()], answer('Restored.'))]
    data = enter('Return to Bye', 'agent> ')
    assert 'Restored.' in data and not api.script, data
    print(path, 'screenshots, key and', gesture['type'], 'repair and replay passed')


def port():
    with socket.socket() as sock:
        sock.bind((HOST, 0))
        return sock.getsockname()[1]


def disconnect_test(shell):
    # Test the standalone command, including a bad load as well as the
    # agent's bad store. Then take away the terminal during a graphics run.
    with remote.ftp(HOST) as ftp:
        ftp.storbinary('STOR /apps/ctest/src/main.c',
                       io.BytesIO(b'int main(void) {\n return *(volatile int *)0;\n}\n'))
        ftp.storbinary('STOR /apps/rtest/src/main.ra2',
                       io.BytesIO(b'func main() { print(input()); }\n'))
    data = shell.run('run ctest', 15)
    assert 'Memory fault at PC' in data and 'near main.c:2 in main' in data, data
    data = shell.run('run rtest "two words"', 15)
    assert 'Output:\ntwo words' in data and 'Exited with status 0' in data, data
    with remote.ftp(HOST) as ftp:
        ftp.storbinary('STOR /apps/rtest/src/main.ra2',
                       io.BytesIO(b'func main() { while true { frame(); } }\n'))
    data = shell.run('run rtest', 15, b'Running test...')
    assert 'Running test...' in data, data
    time.sleep(.2)
    shell.close()
    with remote.ftp(HOST) as ftp:
        for _ in range(30):
            files = ftp.nlst('/apps/rtest/bin')
            if sorted(files) == ['launcher', 'program']:
                break
            time.sleep(.1)
        else:
            raise AssertionError(files)
        ftp.storbinary('STOR /apps/rtest/src/main.ra2',
                       io.BytesIO(b'func main() { print("reconnected"); }\n'))
    again = remote.Telnet(HOST)
    try:
        data = again.run('run rtest', 15)
        assert 'Output:\nreconnected' in data and 'Exited with status 0' in data, data
    finally:
        again.close()
    print('Standalone input, fault location, disconnect cleanup and relaunch passed')


def test_agent(arch='x64'):
    with tempfile.TemporaryDirectory() as tmp, tempfile.TemporaryFile() as kernel_copy:
        cert, key, bundle = (Path(tmp) / name for name in ('test.pem', 'key.pem', 'engine.bundle'))
        subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '2',
                        '-subj', '/CN=agent.test', '-addext', 'subjectAltName=DNS:agent.test',
                        '-keyout', key, '-out', cert], check=True, stderr=subprocess.DEVNULL)
        files = bundle_files((ROOT/f'build/native-webkit-{arch}/native-web.bundle').read_bytes())
        files[b'/certs/roots.der'] += ssl.PEM_cert_to_DER_cert(cert.read_text())
        bundle.write_bytes(sorb(files))
        remote.TELNET, remote.FTP = port(), port()
        net = run_qemu.network(files_port=remote.FTP, telnet_port=remote.TELNET)
        test_host = 'sos2.test-host=10.0.2.2'
        inherit = ()
        if arch == 'x86':
            # BIOS passes boot options inside the bzImage, not via -append.
            import package_v86
            from unittest.mock import patch
            source = ROOT/'build/pc-x86'
            kernel = Path(tmp)/'kernel'
            with patch.object(package_v86, 'COMMAND_LINE', b'sos2.storage=ram ' + test_host.encode()):
                kernel.write_bytes(package_v86.bzimage((source/'linux-boot.bin').read_bytes(),
                                                       (source/'kernel.elf').read_bytes()))
            args = run_qemu.bios_command(kernel, bundle, display='none', net=net, kernel_copy=kernel_copy)
            inherit = (kernel_copy.fileno(),)
        else:
            args = run_qemu.command(display='none', bundle=bundle, arch=arch, ram_only=True,
                                    cpus=2, net=net, boot=[test_host])
        with server(cert, key) as tls, server() as http, subprocess.Popen(args, pass_fds=inherit) as proc:
            try:
                for _ in range(90):
                    if proc.poll() is not None:
                        raise RuntimeError('QEMU stopped')
                    if remote.up(HOST):
                        break
                    time.sleep(.5)
                else:
                    raise TimeoutError('SOS2 did not start its file server')
                shell = remote.Telnet(HOST)
                try:
                    prompt_checks(shell, tls)
                    config_checks(shell, tls, http)
                    assert shell.run('quit', 10) is None
                    shell.close()
                    shell = remote.Telnet(HOST)
                    exercise(shell, tls, False)
                    exercise(shell, http, True)
                    disconnect_test(shell)
                finally:
                    shell.close()
            finally:
                proc.terminate()
                tls.shutdown()
                http.shutdown()


if __name__ == '__main__':
    import argparse
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--arch', choices=('x64', 'arm64', 'arm32', 'x86'), default='x64')
    test_agent(parser.parse_args().arch)
