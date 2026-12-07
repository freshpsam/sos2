"""Pack read-only guest files for SOS2's bounded WebKit runtime."""
from pathlib import Path
import struct
import tempfile


def code_offset(program):
    """The file offset of an ELF executable's one read-only segment (32- or
    64-bit), or None."""
    if len(program) >= 52 and program[:7] == b'\x7fELF\x01\x01\x01':
        phoff, = struct.unpack_from('<I', program, 28)
        size, count = struct.unpack_from('<HH', program, 42)
        if size != 32 or phoff + count * size > len(program):
            return None
        headers = [struct.unpack_from('<8I', program, phoff + i * size) for i in range(count)]
        fixed = [h[1] for h in headers if h[0] == 1 and not h[6] & 2]
    elif len(program) >= 64 and program[:7] == b'\x7fELF\x02\x01\x01':
        phoff, = struct.unpack_from('<Q', program, 32)
        size, count = struct.unpack_from('<HH', program, 54)
        if size != 56 or phoff + count * size > len(program):
            return None
        headers = [struct.unpack_from('<IIQQQQQQ', program, phoff + i * size) for i in range(count)]
        fixed = [h[2] for h in headers if h[0] == 1 and not h[1] & 2]
    else:
        return None
    return fixed[0] if len(fixed) == 1 else None


def code_alignment(program):
    """Where the kernel maps an executable's code in place: a megabyte for
    ARM32's sections (EM_ARM), 2 MiB for the others' blocks
    (vm_shared_adopt)."""
    machine, = struct.unpack_from('<H', program, 18)
    return 0x100000 if machine == 40 else 0x200000


# The executables whose code every process of a kind shares: the engine's and
# the GL library's (kernel/protection/elf_load.c).
SHARED_CODE = (b'/bin/sos2-browser', b'/lib/sos2-gles')


def sorb(files):
    """A SORB of these files (guest paths, as bytes, to contents), its table
    in their order, each file page-aligned after it, as the kernel reads it
    (kernel/protection/runtime_files.c). The shared code of the engine and
    the GL library lies on a megabyte (2 MiB for 64-bit code and x86), as the
    kernels place the whole (phone_resource_arena, boot_memory_resources) and
    QEMU loads its -initrd, so that processes map it in place
    (kernel/protection/elf_load.c); other files fill the gaps before it, as
    the whole stays in memory."""
    if not 0 < len(files) <= 128:
        raise ValueError('a resource bundle holds 1 to 128 files')
    payload = bytearray((16 + 136 * len(files) + 4095) & ~4095)
    offsets = {}

    def place(name):
        offsets[name] = len(payload)
        payload.extend(files[name])
        payload.extend(bytes(-len(payload) % 4096))

    shared = [name for name in files if name in SHARED_CODE and code_offset(files[name]) is not None]
    rest = [name for name in files if name not in shared]
    for name in shared:
        data = files[name]
        gap = -(len(payload) + code_offset(data)) % code_alignment(data)
        for other in sorted(rest, key=lambda other: -len(files[other])):
            size = (len(files[other]) + 4095) & ~4095
            if size <= gap:
                place(other)
                rest.remove(other)
                gap -= size
        payload.extend(bytes(gap))
        place(name)
    for name in rest:
        place(name)
    table = b''.join(struct.pack('<128sII', name, offsets[name], len(files[name])) for name in files)
    payload[:16] = struct.pack('<IIII', 0x42524f53, 1, len(payload), len(files))  # b'SORB'
    payload[16:16+len(table)] = table
    return bytes(payload)


def bundle(output, files):
    """The engine's bundle: these files (guest paths to Paths or bytes) as a
    SORB, by path, written whole."""
    entries = {}
    for name, source in sorted(files.items()):
        encoded = name.encode()
        if not name.startswith('/') or len(encoded) >= 128 or b'\0' in encoded:
            raise ValueError(f'invalid guest path: {name}')
        entries[encoded] = source.read_bytes() if isinstance(source, Path) else source
    payload = sorb(entries)
    if len(payload) > 0x10000000:
        raise ValueError('resource bundle exceeds reserved memory')
    output.parent.mkdir(parents=True, exist_ok=True)
    # Replace the file whole: a QEMU or packager run never reads a partial one.
    with tempfile.TemporaryDirectory(prefix='.' + output.name + '-', dir=output.parent) as staging:
        partial = Path(staging) / output.name
        partial.write_bytes(payload)
        partial.replace(output)
