#!/usr/bin/env python3
"""Check desktop Shell scrollback in RAM-only x64 QEMU. No model required."""
from pathlib import Path
import tempfile
import time

if __package__:
    from .test_agent_live import desktop
else:
    from test_agent_live import desktop


def test_shell_paging():
    with tempfile.TemporaryDirectory() as tmp, desktop() as (shell, monitor):
        def key(*names):
            monitor.command('send-key', keys=[dict(type='qcode', data=k) for k in names],
                            **{'hold-time': 20})
            time.sleep(.06)

        def swipe(down):
            start, end = (92, 204) if down else (204, 92)
            monitor.pointer(715, start, 'left', True)
            time.sleep(.1)
            monitor.pointer(715, 148)
            time.sleep(.1)
            monitor.pointer(715, end, 'left', False)

        def wheel(direction):
            for down in (True, False):
                monitor.pointer(715, 148, 'wheel-' + direction, down)
                time.sleep(.1)

        def rows(count=12):
            # 1280x720 guest, 72 pixels of title bar, 27 per text row.
            # Compare the text away from the pointer and the touch keyboard.
            image = monitor.screen(Path(tmp) / 'shell.png')
            return [image.crop((0, y, 960, y + 27)).tobytes()
                    for y in range(72, 72 + 27 * count, 27)]

        help_text = shell.run('help', 10)
        assert 'Up/Down' not in help_text and help_text.endswith('loader FILE\n\n')
        monitor.click(90, 430)  # Shell + in the dock
        time.sleep(.6)
        for k in [*'help', 'ret', 'up', 'ret', 'up', 'ret', *'draft', 'left']:
            key(k)
        live = rows()
        assert not any(live[-2]) and any(live[-1])
        swipe(True)
        older = rows()
        assert older[6:] == live[:-6] and older != live
        wheel('down')
        assert rows()[3:] == live[:-3]
        wheel('down')
        assert rows() == live
        wheel('up')
        key('x')
        key('backspace')
        assert rows() == live
        key('up')
        assert rows() != live
        key('down')
        assert rows() == live

        monitor.click(790, 288)  # Hide the touch keyboard
        full = rows(24)
        assert full[12:] == live
        key('pgup')
        prior = rows(24)
        assert prior[12:] == full[:12] and prior != full
        swipe(False)
        assert rows(24) == full
        wheel('up')
        monitor.click(32, 82)  # A tap returns to the draft without moving the cursor.
        assert rows() == live

        # A listing longer than either screen must finish without input.
        names = [f'item{i:02d}' for i in range(28)]
        for name in names:
            assert not shell.run(f'mkdir {name}', 10)
        # Rabbit2 can create a filename containing line breaks. It should
        # still occupy just one listing entry and preserve the file size.
        shell.run('rabbit2', 10, b'rabbit2> ')
        command = r'print(write_file("line\nbreak\rfile", "abc"));'
        assert 'true' in shell.run(command, 10, b'rabbit2> ')
        shell.run(':quit', 10)
        expected = ['           3 line?break?file'] + [f'       <DIR> {name}/' for name in names]
        listing = shell.run('ls', 10)
        assert sorted(listing.splitlines()) == sorted(expected)
        key('ctrl', 'c')
        prompt = rows()[-1]
        for k in ('l', 's', 'ret'):
            key(k)
        last = rows()
        assert last[-1] == prompt
        # Walk back through the 29 entries and the prompt, six rows at a time.
        transcript = last
        for _ in range(3):
            swipe(True)
            earlier = rows()
            assert earlier[6:] == transcript[:6]
            transcript = earlier[:6] + transcript
        assert len(set(transcript[:-1])) == len(expected)
        monitor.click(32, 82)
        wheel('down')
        assert rows() == last

        # An editor session should leave the transcript intact without
        # adding the file's contents to scrollback.
        for k in [*'edit', 'spc', *'memo']:
            key(k)
        before = rows()
        key('ret')
        for k in 'private':
            key(k)
        key('ctrl', 'q')
        key('ctrl', 'q')
        key('pgup')
        after = rows()
        assert after[:5] == before[-6:-1] and not any(b''.join(after[7:]))
        print('Shell paging, draft, history, keyboard resizing, listing and editor checks passed')


if __name__ == '__main__':
    test_shell_paging()
