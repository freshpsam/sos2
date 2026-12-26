"""Turn SOS2's UEFI loader, a position-independent ELF (boards/pc/loader/loader.ld), into a PE32+
EFI application: its segments become PE sections at the same addresses, and its relative
relocations PE base relocations, which the firmware applies wherever it loads the image."""
from pathlib import Path
import struct
import sys

from engine.bundle import segments
from tools.package.release import align

IMAGE_BASE, PAGE, FILE_ALIGN = 0x140000000, 0x1000, 0x200
R_X86_64_RELATIVE, REL_DIR64 = 8, 10
# The PE sections' names and characteristics, by the segments' flags.
SECTIONS = {5: (b'.text', 0x60000020), 4: (b'.rdata', 0x40000040), 6: (b'.data', 0xc0000040)}
RELOCATIONS, CODE = 0x42000040, 0x20
AMD64, EFI_APPLICATION = 0x8664, 10
# EXECUTABLE_IMAGE | LARGE_ADDRESS_AWARE; DYNAMIC_BASE | NX_COMPAT | HIGH_ENTROPY_VA.
FILE_FLAGS, DLL_FLAGS = 0x0022, 0x0160


def base_relocations(image, table):
    """Move the image's pointers, which the ELF's relocation table lists, to IMAGE_BASE; returns the
    PE's table: a block for each page with them, or an empty one."""
    pages = {}
    for target, info, addend in struct.iter_unpack('<QQq', table):
        if info != R_X86_64_RELATIVE:
            raise SystemExit(f'the loader has a relocation of type {info & 0xffffffff}: only relative ones move')
        struct.pack_into('<Q', image, target, IMAGE_BASE + addend)
        pages.setdefault(target & -PAGE, []).append(REL_DIR64 << 12 | target % PAGE)
    blocks = b''
    for page, entries in sorted(pages.items()) or [(0, [0])]:
        entries = sorted(entries) + [0] * (len(entries) % 2)
        blocks += struct.pack(f'<II{len(entries)}H', page, 8 + 2 * len(entries), *entries)
    return blocks


def convert(elf):
    *loaded, relocations = segments(elf)
    loaded = [segment for segment in loaded if segment.memory_size]
    end = align(max(segment.address + segment.memory_size for segment in loaded), PAGE)
    image = bytearray(end)
    for segment in loaded:
        image[segment.address:segment.address + segment.size] = elf[segment.offset:segment.offset + segment.size]
    blocks = base_relocations(image, elf[relocations.offset:relocations.offset + relocations.size])
    sections = [(*SECTIONS[segment.flags], segment.address, segment.memory_size,
                 image[segment.address:segment.address + segment.size]) for segment in loaded]
    sections.append((b'.reloc', RELOCATIONS, end, len(blocks), blocks))
    first = sections[0][2]

    headers_size = align(0x40 + 4 + 20 + 240 + 40 * len(sections), FILE_ALIGN)
    table, raw, code_size = b'', b'', 0
    for name, flags, address, size, data in sections:
        data = bytes(data).ljust(align(len(data), FILE_ALIGN), b'\0')
        table += struct.pack('<8sIIIIIIHHI', name, size, address, len(data), headers_size + len(raw) if data else 0,
                             0, 0, 0, 0, flags)
        raw += data
        if flags & CODE:
            code_size += len(data)
    entry, = struct.unpack_from('<Q', elf, 24)
    directories = [(0, 0)] * 16
    directories[5] = (end, len(blocks))
    optional = struct.pack('<HBBIIIIIQIIHHHHHHIIIIHHQQQQII', 0x20b, 0, 0, code_size, len(raw) - code_size, 0, entry,
                           first, IMAGE_BASE, PAGE, FILE_ALIGN, 0, 0, 0, 0, 0, 0, 0, align(end + len(blocks), PAGE),
                           headers_size, 0, EFI_APPLICATION, DLL_FLAGS, 0x100000, 0x1000, 0x100000, 0x1000, 0, 16)
    optional += b''.join(struct.pack('<II', *directory) for directory in directories)
    coff = struct.pack('<HHIIIHH', AMD64, len(sections), 0, 0, 0, len(optional), FILE_FLAGS)
    dos = b'MZ'.ljust(0x3c, b'\0') + struct.pack('<I', 0x40)
    return (dos + b'PE\0\0' + coff + optional + table).ljust(headers_size, b'\0') + raw


if __name__ == '__main__':
    source, destination = map(Path, sys.argv[1:])
    destination.write_bytes(convert(source.read_bytes()))
