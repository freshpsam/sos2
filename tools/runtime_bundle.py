"""Pack read-only guest files for SOS2's bounded WebKit runtime."""
from pathlib import Path
import struct
import tempfile


class PackagingError(ValueError):
    """Invalid or incompatible input; no image should be produced."""


# Programs by architecture: ELF class, ARM's (40), AArch64's (183), x64's
# (62) or x86's (3) machine.
ELF_ARM32 = (1, 40)
ELF_ARM64 = (2, 183)
ELF_X64 = (2, 62)
ELF_X86 = (1, 3)
ELF = {'arm32': ELF_ARM32, 'arm64': ELF_ARM64, 'x64': ELF_X64, 'x86': ELF_X86}
ELF_NAMES = {ELF_ARM32: "ARM32", ELF_ARM64: "AArch64", ELF_X64: "x64", ELF_X86: "x86"}


def static_executable(program, elf, what, hint):
    """Raise unless program is a static executable for elf's architecture,
    without a dynamic loader; what names it and hint says how to build it."""
    name, wide = ELF_NAMES[elf], elf[0] == 2
    if (len(program) < 64 or program[:4] != b"\x7fELF" or tuple(program[4:7]) != (elf[0], 1, 1) or
            struct.unpack_from("<HH", program, 16) != (2, elf[1])):
        raise PackagingError(f"{what} is not an {name} executable; {hint}")
    phoff, = struct.unpack_from("<Q" if wide else "<I", program, 32 if wide else 28)
    size, count = struct.unpack_from("<HH", program, 54 if wide else 42)
    if size != (56 if wide else 32) or not count or phoff + count * size > len(program) or any(
            struct.unpack_from("<I", program, phoff + i * size)[0] in (2, 3) for i in range(count)):
        raise PackagingError(f"{what} must be static {name}, without a dynamic loader")


def bundle_files(data):
    """A SORB's files by name, checked as the kernel checks them."""
    if len(data)<16 or len(data)>256*1024*1024:
        raise PackagingError('native resource bundle size is invalid')
    magic,version,size,count=struct.unpack_from('<4I',data)
    if magic!=0x42524f53 or version!=1 or size!=len(data) or not 1<=count<=128 or 16+count*136>size:
        raise PackagingError('invalid native SORB resource bundle')
    files={}
    for i in range(count):
        name,offset,length=struct.unpack_from('<128sII',data,16+i*136)
        if b'\0' not in name or not name.startswith(b'/') or offset<16+count*136 or offset>size or length>size-offset:
            raise PackagingError('invalid native resource entry')
        name=name.split(b'\0',1)[0]
        if name in files:raise PackagingError('duplicate native resource entry')
        files[name]=data[offset:offset+length]
    return files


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
