"""The system bundle: every file the system's programs read from /, in one SORB, which the
kernel uses in place (kernel/boot/runtime_files.c)."""
from collections import namedtuple
import hashlib
from pathlib import Path
import struct

from tools.host import ROOT, digest, write_outputs

# The executables whose code all their processes share (kernel/process/elf_load.c).
SHARED_CODE = (b'/bin/browser', b'/lib/gles')
MAGIC, VERSION, HEADER, ENTRY = 0x42524f53, 1, 16, 136  # b'SORB'
MAX_FILES, MAX_SIZE, PAGE = 128, 256 << 20, 4096
MACHINES = {'arm32': 40, 'arm64': 183, 'x64': 62, 'x86': 3}  # ELF's e_machine
Segment = namedtuple('Segment', 'offset address size memory_size flags')
# What Update, Shell and the bundle itself are made of. The engine's own steps
# follow their inputs; a bundle older than these is refused (check).
SOURCES = ('engine', 'sdk', 'programs', 'docs/manual.md', 'docs/rabbit2.md', 'third_party/ca-certificates',
           'third_party/publicsuffix', 'third_party/stb', 'tools/host.py', 'tools/targets.py', 'tools/toolchain.py')


def signature():
    """A digest of the files the bundle is built from."""
    files = [path for name in SOURCES for path in ([ROOT/name] if (ROOT/name).is_file() else (ROOT/name).rglob('*'))
             if path.is_file() and path.suffix != '.pyc']
    listed = ''.join(f'{path.relative_to(ROOT)} {digest(path)}\n' for path in sorted(files))
    return hashlib.sha256(listed.encode()).hexdigest()


def stamp(bundle):
    """Where the signature of the bundle's sources is kept."""
    return bundle.with_name(f'{bundle.name}.sources')


def check(bundle):
    """Raise unless the bundle is there and built from the present sources."""
    if not bundle.is_file():
        raise RuntimeError(f'{bundle} is missing; run make engine, or set ENGINE to a bundle')
    if not stamp(bundle).is_file() or stamp(bundle).read_text() != signature():
        raise RuntimeError(f'{bundle} is older than its sources; run make engine')


def entries(data):
    """A SORB's files, as (name, offset, size)."""
    magic, version, size, count = struct.unpack_from('<4I', data)
    if (magic, version, size) != (MAGIC, VERSION, len(data)):
        raise RuntimeError('not a system bundle')
    for index in range(count):
        name, offset, length = struct.unpack_from('<128sII', data, HEADER + index * ENTRY)
        yield name.split(b'\0', 1)[0], offset, length


def files(data):
    """A SORB's files by name."""
    return {name: data[offset:offset + size] for name, offset, size in entries(data)}


def machine(program):
    """An ELF program's architecture (e_machine)."""
    return struct.unpack_from('<H', program, 18)[0]


def segments(program):
    """An ELF program's loaded segments."""
    wide = program[4] == 2
    start, = struct.unpack_from('<Q' if wide else '<I', program, 32 if wide else 28)
    size, count = struct.unpack_from('<HH', program, 54 if wide else 42)
    for header in range(start, start + count * size, size):
        if wide:
            kind, flags, offset, _, address, file_size, memory_size, _ = struct.unpack_from('<2I6Q', program, header)
        else:
            kind, offset, _, address, file_size, memory_size, flags, _ = struct.unpack_from('<8I', program, header)
        if kind == 1:
            yield Segment(offset, address, file_size, memory_size, flags)


def pages(data):
    return (len(data) + PAGE - 1) // PAGE * PAGE


def pack(contents):
    """A SORB of these files (names to contents, as bytes), its table in their order, each file on a page.
    The kernels place it on 2 MiB and map the shared code in place, so that code lies on a megabyte
    of it (2 MiB for 64-bit code and x86); other files fill the gaps before it, as the whole stays
    in memory."""
    if len(contents) > MAX_FILES or any(len(name) >= 128 or not name.startswith(b'/') for name in contents):
        raise RuntimeError(f'a bundle holds at most {MAX_FILES} files, with absolute names under 128 bytes')
    payload = bytearray(HEADER + ENTRY * len(contents))
    payload.extend(bytes(-len(payload) % PAGE))
    offsets = {}

    def place(name):
        offsets[name] = len(payload)
        payload.extend(contents[name].ljust(pages(contents[name]), b'\0'))

    shared = [name for name in contents if name in SHARED_CODE]
    rest = [name for name in contents if name not in shared]
    for name in shared:
        program = contents[name]
        code, = [segment for segment in segments(program) if not segment.flags & 2]
        gap = -(len(payload) + code.offset) % (1 << 20 if machine(program) == MACHINES['arm32'] else 2 << 20)
        for other in sorted(rest, key=lambda other: -len(contents[other])):
            if pages(contents[other]) <= gap:
                gap -= pages(contents[other])
                place(other)
                rest.remove(other)
        payload.extend(bytes(gap))
        place(name)
    for name in rest:
        place(name)
    if len(payload) > MAX_SIZE:
        raise RuntimeError(f'the bundle needs {len(payload)} bytes; the kernel takes {MAX_SIZE}')
    struct.pack_into('<4I', payload, 0, MAGIC, VERSION, len(payload), len(contents))
    for index, (name, data) in enumerate(contents.items()):
        struct.pack_into('<128sII', payload, HEADER + index * ENTRY, name, offsets[name], len(data))
    return bytes(payload)


def write(bundle, contents, sources):
    """Write the bundle of these files (guest names to their contents or paths), and the signature of
    its sources."""
    data = pack({name.encode(): content.read_bytes() if isinstance(content, Path) else content
                 for name, content in sorted(contents.items())})
    stamp(bundle).unlink(missing_ok=True)
    write_outputs([(bundle, data), (stamp(bundle), sources.encode())])
