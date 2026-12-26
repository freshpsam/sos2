"""The devices' ramdisk, SORZ (kernel/boot/bundle.h): the system's files as a bundle, compressed
as one raw LZMA stream, which the kernel expands at boot.

The code of the browser and the GL library, most of it, goes through branch filters first,
which make each call's target absolute, so that calls of one function repeat: xz's for
AArch64, about 7% smaller compressed; for ARM32, mostly Thumb-2 with libraries in ARM, one
for each instruction set over its ranges, about 9%."""
import array
import lzma
import re
import struct
import zlib

from engine import bundle

MAGIC, VERSION, HEADER = 0x5a524f53, 3, 128  # b'SORZ'
ARM64, ARM, THUMB = 1, 2, 3
MAX_FILTERS = 8
# lp=1 suits the 2- and 4-byte instructions: LZMA's own lc=3, lp=0 makes the
# whole about 0.5% larger. The kernel takes lc+lp <= 3.
LC, LP, PB = 2, 1, 2
LZMA = [dict(id=lzma.FILTER_LZMA1, preset=9 | lzma.PRESET_EXTREME, dict_size=64 << 20, lc=LC, lp=LP, pb=PB)]


def arm64_branches(data, position, sign):
    """xz's ARM64 filter (liblzma/simple/arm64.c): BL's and ADRP's targets, relative to each word's
    position in the bundle, become absolute (sign 1), or relative again (-1)."""
    words = array.array('I')
    words.frombytes(data)
    for index, word in enumerate(words):
        address = position + 4 * index
        if word >> 26 == 0x25:
            words[index] = 0x94000000 | word + sign * (address >> 2) & 0x03ffffff
        elif word & 0x9f000000 == 0x90000000:
            source = word >> 29 & 3 | word >> 3 & 0x001ffffc
            if source + 0x00020000 & 0x001c0000:
                continue
            target = source + sign * (address >> 12) & 0xffffffff
            words[index] = (word & 0x9000001f | (target & 3) << 29 | (target & 0x0003fffc) << 3 |
                            -(target & 0x00020000) & 0x00e00000)
    return words.tobytes()


def arm_branches(data, position, sign):
    """The same for ARM's B and BL with the always condition, whose targets count words, and BLX's, a
    Thumb function's, halfwords, with its H bit the lowest."""
    out = bytearray(data)
    for match in re.finditer(rb'[\xea\xeb\xfa\xfb]', data[3::4]):
        at = match.start() * 4
        word, = struct.unpack_from('<I', out, at)
        top, pc = word >> 24, position + at + 8
        if top < 0xfa:
            word = top << 24 | word + sign * (pc >> 2) & 0xffffff
        else:
            target = ((word & 0xffffff) << 1 | top & 1) + sign * (pc >> 1)
            word = (0xfa | target & 1) << 24 | target >> 1 & 0xffffff
        struct.pack_into('<I', out, at, word)
    return bytes(out)


# Thumb-2 instructions up to the next BL, BLX or B.W: a halfword from 0xe800 up
# starts a 32-bit instruction, one from 0xf000 to 0xf7ff a branch if its second
# halfword says so (BLX with its H bit clear).
EVEN, ODD = (b'[' + b''.join(re.escape(bytes([byte])) for byte in range(first, 256, 2)) + b']' for first in (0, 1))
THUMB_BRANCH = re.compile(
    rb'(?:.[\x00-\xe7]|.[\xe8-\xef\xf8-\xff]..|.[\xf0-\xf7](?:.[\x00-\x8f\xa0-\xaf]|' + ODD +
    rb'[\xc0-\xcf\xe0-\xef]))*+.[\xf0-\xf7](?:.[\x90-\x9f\xb0-\xbf\xd0-\xdf\xf0-\xff]|' + EVEN +
    rb'[\xc0-\xcf\xe0-\xef])', re.DOTALL)


def thumb_branches(data, position, sign):
    """The same for Thumb-2's BL, BLX and B.W, whose 24-bit fields hold the target in halfwords, with S,
    J1 and J2 as its top bits; BLX's counts from the word-aligned PC. Both ways see the same
    instructions, as the bits THUMB_BRANCH reads stay."""
    out, at = bytearray(data), 0
    while match := THUMB_BRANCH.match(data, at):
        at = match.end()
        first, second = struct.unpack_from('<2H', data, at - 4)
        pc = position + at if second & 0xd000 != 0xc000 else position + at & ~3
        if sign > 0:
            s = first >> 10 & 1
            target = (s << 23 | (~(second >> 13 ^ s) & 1) << 22 | (~(second >> 11 ^ s) & 1) << 21 |
                      (first & 0x3ff) << 11 | second & 0x7ff) + (pc >> 1) & 0xffffff
            first = first & 0xf800 | target >> 13
            second = second & 0xd000 | (target >> 12 & 1) << 13 | (target >> 11 & 1) << 11 | target & 0x7ff
        else:
            offset = ((first & 0x7ff) << 13 | (second >> 13 & 1) << 12 | second & 0xfff) - (pc >> 1) & 0xffffff
            s = offset >> 23
            first = first & 0xf800 | s << 10 | offset >> 11 & 0x3ff
            second = (second & 0xd000 | (~(offset >> 22 ^ s) & 1) << 13 | (~(offset >> 21 ^ s) & 1) << 11 |
                      offset & 0x7ff)
        struct.pack_into('<2H', out, at - 4, first, second)
    return bytes(out)


BRANCHES = {ARM64: arm64_branches, ARM: arm_branches, THUMB: thumb_branches}


def filtered(data, filters, sign):
    out = bytearray(data)
    for kind, start, end in filters:
        out[start:end] = BRANCHES[kind](bytes(out[start:end]), start, sign)
    return bytes(out)


def arm32_filters(program, position):
    """An ARM32 program's code by instruction set, in 4 KiB blocks: ARM where at least 40% of the words
    carry ARM's always condition, else Thumb-2. The kernel's code only suffers a poor choice in size."""
    code, = [segment for segment in bundle.segments(program) if segment.flags & 1]
    start, end = code.offset, code.offset + code.size // 4 * 4
    always = program[start + 3:end:4].translate(bytes(0xe0 <= byte <= 0xef for byte in range(256)))
    filters = []
    for block in range(start, end, 4096):
        words = always[(block - start) // 4:(block - start) // 4 + 1024]
        kind, stop = ARM if 10 * sum(words) >= 4 * len(words) else THUMB, position + min(end, block + 4096)
        if filters and filters[-1][0] == kind:
            filters[-1][2] = stop
        else:
            filters.append([kind, position + block, stop])
    return filters


def branch_filters(data):
    """The filters for a bundle's shared code, as [kind, start, end], in order; the shortest join their
    neighbours in the same program until MAX_FILTERS are left."""
    programs = []
    for name, position, size in bundle.entries(data):
        if name not in bundle.SHARED_CODE:
            continue
        program = data[position:position + size]
        if bundle.machine(program) == bundle.MACHINES['arm64']:
            programs.append([[ARM64, position, position + size // 4 * 4]])
        elif bundle.machine(program) == bundle.MACHINES['arm32']:
            programs.append(arm32_filters(program, position))
    while sum(map(len, programs)) > MAX_FILTERS:
        filters, index = min(((filters, index) for filters in programs if len(filters) > 1
                              for index in range(len(filters))), key=lambda at: at[0][at[1]][2] - at[0][at[1]][1])
        _, start, end = filters.pop(index)
        if index:
            filters[index - 1][2] = end
            if index < len(filters):  # its two neighbours are of one kind
                filters[index - 1][2] = filters.pop(index)[2]
        else:
            filters[0][1] = start
    return sorted((branch for filters in programs for branch in filters), key=lambda branch: branch[1])


def compress(files):
    """The ramdisk of these files, by name."""
    data = bundle.pack(files)
    filters = branch_filters(data)
    stream = lzma.compress(filtered(data, filters, 1), format=lzma.FORMAT_RAW, filters=LZMA)
    # An image that does not expand leaves its device without a system.
    if filtered(lzma.decompress(stream, format=lzma.FORMAT_RAW, filters=LZMA), filters, -1) != data:
        raise RuntimeError('the compressed resources do not expand to the system')
    header = struct.pack('<8I', MAGIC, VERSION, HEADER, len(stream), len(data), zlib.crc32(stream), zlib.crc32(data),
                         (PB * 5 + LP) * 9 + LC)
    header += b''.join(struct.pack('<3I', kind, start, end - start) for kind, start, end in filters)
    return header.ljust(HEADER, b'\0') + stream
