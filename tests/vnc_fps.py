"""Measure completed Tight updates from SOS2 while a video plays (requires Pillow):
python3 -m tests.vnc_fps HOST.

This replaces the connected viewer. Compare each decoded image with the
previous one in the middle third of the screen, excluding the desktop clock
and player edges. The result measures visible changes at this client.
"""
import argparse
from hashlib import blake2b
from io import BytesIO
import socket
import struct
import time
import zlib

from PIL import Image


class Viewer:
    def __init__(self, sock, stream, quality, continuous):
        self.stream = stream
        self.sock = sock
        self.received = 0
        self.z = zlib.decompressobj()
        version = b'RFB 003.008\n'
        if self.read(12) != version:
            raise ValueError('Expected RFB 3.8')
        sock.sendall(version)
        if self.read(2) != b'\x01\x01':
            raise ValueError('Expected SOS2 security type None')
        sock.sendall(b'\x01')
        if self.read(4) != bytes(4):
            raise ValueError('Connection rejected')
        sock.sendall(b'\x01')
        size = self.read(4)
        w, h = struct.unpack('>HH', size)
        self.read(16)  # SOS2 starts in 24-bit true colour
        if self.read(4) != struct.pack('>I', 4) or self.read(4) != b'SOS2' or not 0 < w * h <= 1920 * 1080:
            raise ValueError('Expected an SOS2 desktop')
        self.screen = Image.new('RGB', (w, h))
        self.region = (w // 3, h // 3, 2 * w // 3, 2 * h // 3)
        area = bytes(4) + size
        encodings = [7, quality - 32, -224]  # Tight, JPEG quality, LastRect
        if continuous:
            encodings.append(-313)
        sock.sendall(struct.pack('>BBH' + 'i' * len(encodings), 2, 0, len(encodings), *encodings))
        if continuous and self.read(1) != b'\x96':  # EndOfContinuousUpdates
            raise ValueError('Expected ContinuousUpdates support')
        self.request = b'' if continuous else b'\x03\x01' + area
        sock.sendall((b'\x96\x01' if continuous else b'\x03\x00') + area)

    def read(self, n):
        data = self.stream.read(n)
        if len(data) != n:
            raise EOFError('Viewer disconnected')
        self.received += n
        return data

    def payload(self):
        length = self.read(1)[0]
        if length & 128:
            second = self.read(1)[0]
            length = (length & 127) | ((second & 127) << 7)
            if second & 128:
                length |= self.read(1)[0] << 14
        return self.read(length)

    def rectangle(self, w, h):
        ctrl = self.read(1)[0]
        if ctrl & 1:
            self.z = zlib.decompressobj()
        kind = ctrl >> 4
        if kind == 9:
            im = Image.open(BytesIO(self.payload()), formats=['JPEG'])
            if im.size != (w, h):
                raise ValueError('Wrong JPEG size')
            return im
        if kind == 8:
            return Image.new('RGB', (w, h), tuple(self.read(3)))
        colors = 0
        if kind == 4 and self.read(1) == b'\x01':
            colors = self.read(1)[0] + 1
            palette = self.read(3 * colors)
        elif kind:
            raise ValueError('Unexpected Tight filter')
        n = h * ((w + 7) // 8 if colors == 2 else w if colors else w * 3)
        pixels = self.read(n) if n < 12 else self.z.decompress(self.payload(), n + 1)
        if len(pixels) != n:
            raise ValueError('Wrong Tight data length')
        if not colors:
            return Image.frombytes('RGB', (w, h), pixels)
        if colors == 2:
            mask = Image.frombytes('1', (w, h), pixels)
            pixels = mask.convert('L').point([0] + [1] * 255).tobytes()
        im = Image.frombytes('P', (w, h), pixels)
        im.putpalette(palette)
        return im

    def frame(self):
        message, count = struct.unpack('>HH', self.read(4))
        if message != 0:
            raise ValueError('Expected FramebufferUpdate')
        for _ in range(count):
            x, y, w, h, encoding = struct.unpack('>4Hi', self.read(12))
            if encoding == -224:
                break
            if encoding != 7 or not w or not h or x + w > self.screen.width or y + h > self.screen.height:
                raise ValueError('Invalid Tight rectangle')
            self.screen.paste(self.rectangle(w, h), (x, y))
        if self.request:
            self.sock.sendall(self.request)
        return blake2b(self.screen.crop(self.region).tobytes(), digest_size=16).digest()


def measure(viewer, seconds):
    previous = viewer.frame()  # exclude the initial refresh
    start = time.monotonic()
    initial = viewer.received
    changes = [0] * seconds
    updates = 0
    while (remaining := start + seconds - time.monotonic()) > 0:
        viewer.sock.settimeout(remaining)
        try:
            frame = viewer.frame()
        except TimeoutError:
            break
        second = int(time.monotonic() - start)
        if second >= seconds:
            break
        updates += 1
        if frame != previous:
            changes[second] += 1
            previous = frame
    print('Visible changes per second', *changes)
    rate = (viewer.received - initial) * 8 / seconds / 1e6
    print(f'{viewer.screen.width}x{viewer.screen.height}  {updates} updates  '
          f'{sum(changes)} changes in {seconds}s  {sum(changes)/seconds:.2f} FPS  {rate:.2f} Mbit/s')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(prog='python3 -m tests.vnc_fps', description=__doc__)
    parser.add_argument('host')
    parser.add_argument('--port', type=int, default=5900)
    parser.add_argument('--seconds', type=int, default=20)
    parser.add_argument('--quality', type=int, choices=range(10), default=4)
    parser.add_argument('--continuous', action='store_true', help='subscribe instead of requesting each update')
    args = parser.parse_args()
    if args.seconds < 1:
        parser.error('seconds must be positive')
    with socket.create_connection((args.host, args.port), timeout=15) as sock, sock.makefile('rb') as stream:
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        measure(Viewer(sock, stream, args.quality, args.continuous), args.seconds)
