#!/usr/bin/env python3
"""Opt-in live model test for SOS2's native agent. No canned model replies.

Build the x64 kernel and engine first. Start a local, OpenAI-compatible
vision server with function calling, then supply its port and model.
The RAM-only guests use fresh projects. Evidence goes under build/ by default.
"""
import argparse
import base64
from contextlib import contextmanager, closing
import ftplib
from http.client import HTTPConnection
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import math
from pathlib import Path
import socket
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

HOST = '127.0.0.1'
BUNDLE = ROOT / 'build/native-webkit-x64/native-web.bundle'


class Trace(BaseHTTPRequestHandler):
    """Forward the exact request and response. Keep only visible tool evidence."""

    def log_message(self, *args):
        pass

    def do_POST(self):
        if self.path != '/v1/chat/completions':
            self.send_error(404)
            return
        data = self.rfile.read(int(self.headers['Content-Length']))
        messages = json.loads(data)['messages']
        server = self.server
        server.round += 1
        name = f'{server.phase}-{server.round:02}'
        images = []
        if isinstance(messages[-1].get('content'), list):
            for part in messages.pop()['content']:
                if part['type'] == 'image_url':
                    header, encoded = part['image_url']['url'].split(',', 1)
                    assert header == 'data:image/png;base64'
                    file = server.folder / f'{name}-{len(images)+1}.png'
                    file.write_bytes(base64.b64decode(encoded, validate=True))
                    images.append(file.name)
        results = []
        for message in reversed(messages):
            if message['role'] != 'tool':
                break
            results.insert(0, message['content'][:1600])
        start = time.monotonic()
        print(f'  {name}  {len(images)} image(s)', flush=True)
        try:
            with closing(HTTPConnection(server.model_host, server.model_port, timeout=180)) as client:
                client.request('POST', self.path, data, {'Content-Type': 'application/json'})
                response = client.getresponse()
                body = response.read()
        except OSError as exc:
            print('Model connection error', exc, flush=True)
            self.send_error(502)
            return
        if response.status == 200:
            reply = json.loads(body)
            msg = reply['choices'][0]['message']
            finish = reply['choices'][0].get('finish_reason')
            calls = [call['function'] for call in msg.get('tool_calls') or []]
            action = ', '.join(call['name'] for call in calls) or finish or 'answer'
            entry = dict(calls=calls, results=results, images=images, usage=reply.get('usage'),
                         finish=finish, answer=bool(msg.get('content')) and not calls
                         and finish in ('stop', None))
            (server.folder / f'{name}.json').write_text(json.dumps(entry, indent=2))
            print(f'    {action} ({time.monotonic()-start:.1f}s)', flush=True)
        else:
            print('Model returned', response.status, body[:300], flush=True)
        self.send_response(response.status)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)


class Monitor:
    """Exercise the installed app through QEMU's tablet, keyboard and display."""
    def __init__(self, sock):
        self.stream = sock.makefile('rwb', buffering=0)
        assert 'QMP' in json.loads(self.stream.readline())
        self.command('qmp_capabilities')

    def command(self, name, **args):
        self.stream.write(json.dumps(dict(execute=name, arguments=args)).encode() + b'\n')
        while True:
            reply = json.loads(self.stream.readline())
            if 'event' not in reply:
                if 'error' in reply:
                    raise RuntimeError(reply['error'])
                return reply['return']

    @staticmethod
    def pixel(x, y):
        # First physical pixel of this logical cell, as in gfx_scaled_edge.
        return math.ceil(x * 1280 / 853), math.ceil(y * 720 / 480)

    def pointer(self, x, y, button=None, down=False):
        # Invert input.c's floor(value * (extent - 1) / 32767). Scaling
        # directly from logical units can land one pixel outside the cell.
        px, py = self.pixel(x, y)
        pos = []
        for axis, v, extent in [('x', px, 1280), ('y', py, 720)]:
            value = min(32767, round((v + .5) * 32767 / (extent - 1)))
            pos.append(dict(type='abs', data=dict(axis=axis, value=value)))
        if button:
            pos.append(dict(type='btn', data=dict(button=button, down=down)))
        self.command('input-send-event', events=pos)

    def click(self, x, y, hold=.12):
        for down in (True, False):
            self.pointer(x, y, 'left', down)
            time.sleep(hold if down else .12)

    def screen(self, path):
        time.sleep(.35)
        self.command('screendump', filename=str(path), format='png')
        with Image.open(path) as im:
            assert im.size == (1280, 720), im.size
            return im.convert('RGB')

    def check(self, folder, phase):
        self.screen(folder / f'{phase}-dock.png')
        self.click(93, 334)  # first app in a fresh guest
        states = {}
        for action, (event, _) in STEPS.items():
            if event is None:
                time.sleep(.5)
            elif event == 'space':
                self.command('send-key', keys=[dict(type='qcode', data='spc')], **{'hold-time': 100})
            else:
                x, y = event
                self.click(x, y + 48, hold=.35 if action == 'hold' else .12)
            image = self.screen(folder / f'{phase}-dock-{action}.png')
            # Sample the button and its surroundings in logical units. A
            # full-screen color change must not pass as a working button.
            def rgb(x, y):
                return image.getpixel(self.pixel(x, y + 48))

            samples = [rgb(x, y) for x in (110, 200, 290) for y in (110, 160, 210)]
            color = max(samples, key=samples.count)
            states[action] = '#%02X%02X%02X' % color
            if samples.count(color) < 7 or any(rgb(x, y) == color for x, y in
                                              [(90, 160), (310, 160), (200, 230)]):
                states[action] += ' (unexpected shape)'
        self.click(60, 24)  # close this app, keeping Telnet active
        print(f'  Dock checks {states}', flush=True)
        return states


def port():
    with socket.socket() as s:
        s.bind((HOST, 0))
        return s.getsockname()[1]


def wait_for_shell(proc):
    deadline = time.monotonic() + 60
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            raise RuntimeError('QEMU stopped')
        try:
            return remote.Telnet(HOST, timeout=5)
        except (OSError, EOFError):
            time.sleep(.5)
    raise TimeoutError('SOS2 did not start')


@contextmanager
def desktop(*, files=False):
    with tempfile.TemporaryDirectory() as tmp:
        remote.TELNET = port()
        # Only the live test transfers files. Leave QEMU's fixed FTP data
        # ports free for other guests when testing the desktop alone.
        if files:
            remote.FTP = port()
        net = run_qemu.network(files_port=remote.FTP if files else None, telnet_port=remote.TELNET)
        args = run_qemu.command(arch='x64', ram_only=True, bundle=BUNDLE, display='none',
                                cpus=2, net=net, boot=['sos2.test-host=10.0.2.2'])
        qmp = tmp + '/qmp'
        args.extend(['-qmp', f'unix:{qmp},server=on,wait=off'])
        with subprocess.Popen(args) as proc, socket.socket(socket.AF_UNIX) as sock:
            try:
                with closing(wait_for_shell(proc)) as shell:
                    sock.settimeout(10)
                    sock.connect(qmp)
                    monitor = Monitor(sock)
                    with closing(monitor.stream):
                        yield shell, monitor
            finally:
                proc.terminate()


@contextmanager
def guest(model_port, folder, model_host=HOST):
    with ThreadingHTTPServer((HOST, 0), Trace) as api, desktop(files=True) as (shell, monitor):
        api.folder, api.model_host, api.model_port = folder, model_host, model_port
        threading.Thread(target=api.serve_forever, daemon=True).start()
        try:
            yield shell, api, monitor
        finally:
            api.shutdown()


def ask(shell, api, project, phase, prompt):
    api.phase, api.round = phase, 0
    print(f'[{project}/{phase}] {prompt}', flush=True)
    greeting = shell.run('agent ' + project, 15, b'agent> ')
    if not greeting or 'agent> ' not in greeting:
        raise RuntimeError(greeting or 'Agent did not start')
    result = shell.run(prompt, 1200, b'agent> ')
    if result is None:
        raise RuntimeError('Shell disconnected')
    (api.folder / f'{phase}.txt').write_text(prompt + '\n' + result)
    print(result[-1000:], flush=True)
    shell.run(':quit', 15)
    return result


SPEC = ('A dark background and a single solid red (#FF0000) rectangular button at logical '
        'x=100 y=100 width=200 height=120. Tap inside to make it green (#00FF00). '
        'Taps outside do nothing. Space resets it to red. Keep it running. '
        'Draw a short heading above the button.')
CHECK = ('Check the appearance and both controls with ui_test. Take screenshots at startup '
         'and after tapping (200,160), then press Space and check the final image. '
         'Fix any problems, retest and report your results.')
# Keep the original repeat-tap sequence independent of the edge checks.
# Reset before each edge so a green button cannot mask a bad hit test.
STEPS = {
    'initial': (None, '#FF0000'),
    'outside': ((430, 200), '#FF0000'),
    'tap': ((200, 160), '#00FF00'),
    'repeat': ((200, 160), '#00FF00'),
    'space': ('space', '#FF0000'),
    'hold': ((200, 160), '#00FF00'),
    'reset-right': ('space', '#FF0000'),
    'right': ((300, 160), '#FF0000'),
    'reset-bottom': ('space', '#FF0000'),
    'bottom': ((200, 220), '#FF0000'),
    'reset-corner': ('space', '#FF0000'),
    'corner': ((299, 219), '#00FF00'),
}
EXPECTED = {step: color for step, (_, color) in STEPS.items()}
OBSERVE = ('Without reading or changing any files or requesting pixel values, use only '
           'screenshots to identify the heading and the fill color of the rectangle at '
           'startup, after tapping (200,160), and after pressing Space. Use a single ui_test '
           'with these actions in order: screenshot, tap, screenshot, key. The final image '
           'is automatic. Report what you actually see in order.')


def exercise(language, model, model_port, folder, source=None, issue=None, model_host=HOST):
    filename = 'main.c' if language == 'C' else 'main.ra2'
    project = 'ctile' if language == 'C' else 'rtile'
    folder.mkdir(parents=True, exist_ok=False)
    with guest(model_port, folder, model_host) as (shell, api, monitor):
        # Enter the keyless provider in the fresh guest's Shell editor.
        config = {'agent': {'api_base': f'http://agent.test:{api.server_port}/v1', 'model': model}}
        shell.sock.sendall(b'edit /data/settings/shell.json\r' + json.dumps(config).encode() + b'\x13\x11')
        shell.until_prompt(15)
        entry = f'/apps/{project}/src/{filename}'
        before = None
        if source:
            shell.run('create ' + project, 10)
            remote.put(HOST, source, entry)
            remote.get(HOST, entry, folder / ('before-' + filename))
            # A build error would start an automatic repair even in a
            # read-only observation task. Only observe runnable examples.
            if 'Built ' + project in shell.run('build ' + project, 30):
                before = monitor.check(folder, 'before')
                ask(shell, api, project, 'observe', OBSERVE)
                remote.get(HOST, entry, folder / ('observed-' + filename))
                if (folder / ('observed-' + filename)).read_bytes() != source.read_bytes():
                    print('Model changed the example during observation. Restoring it for repair.')
                    remote.put(HOST, source, entry)
            phase = 'repair'
            prompt = (f'Debug this {language} project. It should do the following. {SPEC} '
                      'Find and fix any bugs. Verify the complete tap and reset sequence in '
                      'ONE ui_test since each invocation restarts the app. Report the results.')
            if issue:
                prompt += ' Reported behavior: ' + issue
        else:
            phase = 'create'
            prompt = f'Create a {language} app in {filename}. {SPEC} {CHECK}'
        result = ask(shell, api, project, phase, prompt)
        turns = [json.loads(file.read_text()) for file in sorted(folder.glob(phase + '-??.json'))]
        calls = [tool['name'] for turn in turns for tool in turn['calls']]
        summary = dict(model=model, language=language, phase=phase, before=before, rounds=api.round, calls=calls,
                       images=sum(len(t['images']) for t in turns),
                       finished=bool(turns and turns[-1]['answer'] and len(turns) == api.round),
                       dock=None)
        try:
            remote.get(HOST, entry, folder / filename)
        except ftplib.error_perm as error:
            print('Could not recover program source:', error)
        else:
            summary['dock'] = monitor.check(folder, phase)
        summary['passed'] = (summary['finished'] and summary['dock'] == EXPECTED
                             and 'ui_test' in calls and summary['images'] > 0
                             and 'Built ' + project in result)
        (folder / 'checks.json').write_text(json.dumps(summary, indent=2))
        return summary['passed']


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--host', default=HOST, help='Trusted model server host for plain HTTP (default 127.0.0.1)')
    parser.add_argument('--port', type=int, required=True, help='Model server port')
    parser.add_argument('--model', required=True)
    parser.add_argument('--language', choices=['C', 'Rabbit2', 'both'], default='both')
    parser.add_argument('--source', type=Path, help='Run a blind visual check and a repair on an existing single-file example')
    parser.add_argument('--issue', help='Optional symptom to describe to the model during repair')
    parser.add_argument('--output', type=Path, default=ROOT/'build/tmp'/time.strftime('live-agent-%Y%m%d-%H%M%S'))
    options = parser.parse_args()
    if options.source and options.language == 'both':
        parser.error('--source requires one language')
    if options.issue and (not options.source or not options.issue.isprintable()):
        parser.error('--issue requires --source and one line of text')
    print('Saving evidence to', options.output)
    passed = True
    for language in (['C', 'Rabbit2'] if options.language == 'both' else [options.language]):
        passed &= exercise(language, options.model, options.port, options.output.resolve() / language,
                           options.source, options.issue, options.host)
    sys.exit(0 if passed else 1)
