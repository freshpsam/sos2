"""The 32-bit system's files for the v86 emulator (docs/x86.md), https://copy.sh/v86/, which make
x86-run starts in QEMU too: the kernel as a bzImage, its resources as an initrd, and an empty
data disk, small enough for v86, which keeps up to 256 MiB in memory, to hand it back."""
import lzma
import os
import struct

from engine import bundle
from tools.disk import gpt
from tools.host import ROOT
from tools.package import release
from tools.package.resources import compress
from tools.targets import MIB

BZIMAGE, INITRD, DISK = 'sos2-x86.bzimage', 'sos2-x86.initrd', 'sos2-x86-data.img'
DISK_MIB = 194
COMMAND_LINE = b'sos2.storage=installed'
# boards/v86/linux_boot.S: the Linux boot protocol's fields, and its own.
SETUP_SECTORS, SYSTEM_SIZE, CODE32_START, KERNEL_FIELDS = 0x1f1, 0x1f4, 0x214, 0x230
# boards/pc/boot_info.h: the boot information, and its command line.
BOOT_INFO, BOOT_INFO_COMMAND_LINE = b'SOS2INFO', 88


def bzimage(setup, kernel):
    """The kernel's loaded bytes behind the Linux boot protocol's front."""
    entry, = struct.unpack_from('<I', kernel, 24)
    loaded = [segment for segment in bundle.segments(kernel) if segment.memory_size]
    base, end = min(part.address for part in loaded), max(part.address + part.memory_size for part in loaded)
    image = bytearray(release.align(max(part.address + part.size for part in loaded) - base, 4))
    for segment in loaded:
        at = segment.address - base
        image[at:at + segment.size] = kernel[segment.offset:segment.offset + segment.size]
    setup = bytearray(setup.ljust(release.align(len(setup), gpt.SECTOR), b'\0'))
    line = setup.index(BOOT_INFO) + BOOT_INFO_COMMAND_LINE
    setup[line:line + len(COMMAND_LINE)] = COMMAND_LINE
    load, = struct.unpack_from('<I', setup, CODE32_START)
    if load + len(image) > base:
        raise RuntimeError(f'the kernel at {base:#x} would overlap its bytes at {load:#x}')
    setup[SETUP_SECTORS] = len(setup) // gpt.SECTOR - 1
    struct.pack_into('<I', setup, SYSTEM_SIZE, (len(image) + 15) // 16)
    struct.pack_into('<4I', setup, KERNEL_FIELDS, entry, base, len(image),
                     max(release.align(end, 4), base + len(image)))
    return bytes(setup + image)


def data_disk(name, mib):
    """The disk's contents: a partition table and one empty data volume."""
    volume = release.userdata()
    regions = gpt.table(mib * MIB, [(gpt.DATA, gpt.unique(name, 'v86-data'), MIB, (mib - 2) * MIB, 'sos2-data')],
                        gpt.unique(name, 'v86-disk'))
    return regions | {MIB: volume}


def package(files, name):
    kernel, setup = ((ROOT/'build/kernel/x86'/file).read_bytes() for file in ('kernel.elf', 'linux-boot.bin'))
    image, initrd = bzimage(setup, kernel), compress(files)
    mib = int(os.environ.get('DISK_MIB') or DISK_MIB)
    disk = bytearray(DISK_MIB * MIB)
    for offset, data in data_disk(name, DISK_MIB).items():
        disk[offset:offset + len(data)] = data
    return {ROOT/f'build/x86/{BZIMAGE}': image, ROOT/f'build/x86/{INITRD}': initrd,
            ROOT/f'build/x86/{DISK}': lambda path: gpt.write(path, data_disk(name, mib), mib * MIB),
            **release.installation('x86', name, {
                BZIMAGE: image, INITRD: initrd, f'{DISK}.xz': lzma.compress(disk, preset=6)}, files, (
                f'it starts in a web browser: under Setup on https://copy.sh/v86/, give {BZIMAGE} as the kernel image '
                f'(bzImage), {INITRD} as the initrd and, to keep apps and data, {DISK}, uncompressed, as the hard disk '
                'image; set the memory to 2048 MB and turn ACPI on. Before leaving, save the disk with Get hard disk '
                'image and start from that file next time. Build apps in Shell. Replace the system with new files from '
                'here (docs/x86.md):'), [f'xz -dk {DISK}.xz'])}
