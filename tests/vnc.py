"""Check the remote desktop's Tight encoder (kernel/remote) and vnc_fps.py's counter on this computer, with
its C compiler and Pillow: python3 -m tests.vnc."""
from contextlib import redirect_stdout
from io import BytesIO, StringIO
from pathlib import Path
import struct
import subprocess
import tempfile
from unittest.mock import Mock, patch

from tests.vnc_fps import Viewer, measure
from tools.host import ROOT


class Recording(BytesIO):
    def read(self, size):
        data = super().read(size)
        if not data:
            raise TimeoutError  # no further changes before the sampling deadline
        return data


def check(updates):
    # RFB handshake and ServerInit before the recorded FramebufferUpdates.
    header = b'RFB 003.008\n\x01\x01' + bytes(4) + struct.pack('>HH16xI', 1280, 720, 4) + b'SOS2'
    stream = Recording(header + updates)
    viewer = Viewer(Mock(), stream, 9, False)
    frames = []
    for _ in range(6):
        frames.append(viewer.frame())
        grid = viewer.screen.crop((800, 48, 1280, 720)).tobytes()
        if len(frames) == 1:
            original = grid
        assert grid == original, 'a moving picture changed adjacent stationary detail'
    assert stream.tell() == len(header) + len(updates)
    a, b = frames[:2]
    assert a != b and frames == [a, b, a, b, a, a]

    stream.seek(0)
    output = StringIO()
    with redirect_stdout(output), patch('tests.vnc_fps.time.monotonic', return_value=0):
        measure(Viewer(Mock(), stream, 9, False), 1)
    assert '5 updates  4 changes' in output.getvalue(), output.getvalue()


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'vnc-test'
        subprocess.run(['cc', '-O2', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
                        '-iquote', 'kernel', '-iquote', 'sdk', '-idirafter', 'sdk/include', '-Iarch/x64/include',
                        '-idirafter', 'kernel/net/lwip', '-Ithird_party/lwip/src/include',
                        '-Ithird_party/littlefs', '-DLFS_CONFIG=storage/lfs_config.h', 'tests/vnc.c',
                        'kernel/remote/vnc_update.c', 'kernel/remote/vnc_encode.c', 'kernel/remote/jpeg.c',
                        'kernel/remote/deflate.c', '-o', exe], cwd=ROOT, check=True)
        for lastrect in (0, 1):
            check(subprocess.check_output([exe, str(lastrect)], timeout=30))
            print(f'Tight, LastRect={lastrect}: passed')
