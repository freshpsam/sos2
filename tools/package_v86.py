#!/usr/bin/env python3
"""The x86 system for the v86 emulator (https://copy.sh/v86/), which QEMU's
BIOS PC starts too (make x86-run); never accesses a disk. Writes to
--output-dir:
  sos2-x86.bzimage  the x86 PC kernel (build/pc-x86/kernel.elf), its loadable
                    bytes behind the Linux boot protocol front
                    arch/x86/linux_boot.S (--setup), with the command line
                    sos2.storage=installed in its boot information: v86's
                    "Kernel image (bzimage)"
  sos2-x86.initrd   its resources, engine included, as on x64
                    (tools/package_pc.py): SORZ-compressed, with a RAM-only
                    storage policy, which that command line lifts for a data
                    disk
  sos2-x86-data.img that data disk: a GPT with a sos2-data partition
                    alone, provisioned with the apps and data roots and expanded
                    on first boot (boards/pc/ata.c): v86's "Hard
                    disk image", 194 MiB, under the 256 MiB v86 keeps in
                    memory, so that it can hand the disk back
--install-dir writes the system artifacts for tools/publish_pages.py: the bzImage, the
initrd, the data disk xz-compressed and install.json. There is no system
update: a release is new files for the page. docs/x86.md says how to start
them."""

import argparse
import lzma
from pathlib import Path
import struct
import sys

import package_pc
import pc_disk
from host_tools import write_outputs
from pc_disk import SECTOR
from runtime_bundle import ELF_X86, PackagingError, static_executable
from system_image import fresh_userdata
from targets import MIB, TARGETS

# The data disk: the sos2-data partition, 1 MiB in.
DATA_DISK_SIZE = 194 * MIB
COMMAND_LINE = b'sos2.storage=installed'
PT_LOAD = 1
# arch/x86/linux_boot.S: the Linux boot protocol's fields, and its own.
SETUP_SECTS = 0x1F1
SYSSIZE = 0x1F4
BOOT_FLAG = 0x1FE
HEADER = 0x202
CODE32_START = 0x214
KERNEL_FIELDS = 0x230
# include/boot/sos2_boot_info.h: the boot information's magic, size and
# command line.
BOOT_INFO_MAGIC = (0x4F464E4932534F53).to_bytes(8, 'little')
BOOT_INFO_SIZE = 6496
BOOT_INFO_COMMAND_LINE, COMMAND_LINE_MAX = 88, 256
NAMES = ('sos2-x86.bzimage', 'sos2-x86.initrd', 'sos2-x86-data.img')


def kernel_image(kernel):
    """The kernel's loadable bytes as they lie from its lowest address, padded
    to a multiple of 4; its entry; that address; the end of its memory."""
    entry, phoff = struct.unpack_from('<II', kernel, 24)
    size, count = struct.unpack_from('<HH', kernel, 42)
    loads = []
    for i in range(count):
        kind, offset, _, address, file_size, memory_size = struct.unpack_from('<6I', kernel, phoff + i * size)
        if kind == PT_LOAD and memory_size:
            if offset + file_size > len(kernel) or file_size > memory_size:
                raise PackagingError('the kernel has a segment beyond its file; run make x86')
            loads.append((address, offset, file_size, memory_size))
    if not loads:
        raise PackagingError('the kernel has nothing to load; run make x86')
    base = min(load[0] for load in loads)
    end = max(address + memory_size for address, _, _, memory_size in loads)
    image = bytearray(max(address + file_size for address, _, file_size, _ in loads) - base)
    for address, offset, file_size, _ in loads:
        image[address - base:address - base + file_size] = kernel[offset:offset + file_size]
    image.extend(bytes(-len(image) % 4))
    if not base <= entry < base + len(image):
        raise PackagingError("the kernel's entry is outside its bytes; run make x86")
    return bytes(image), entry, base, max(end + -end % 4, base + len(image))


def bzimage(setup, kernel):
    """setup (build/pc-x86/linux-boot.bin) in whole sectors, its fields and
    command line filled in, then the kernel's bytes."""
    if len(setup) < KERNEL_FIELDS + 16 or setup[BOOT_FLAG:BOOT_FLAG + 2] != b'\x55\xaa' or \
            setup[HEADER:HEADER + 4] != b'HdrS':
        raise PackagingError('--setup is not arch/x86/linux_boot.S; run make x86')
    setup = bytearray(setup + bytes(-len(setup) % SECTOR))
    info = setup.find(BOOT_INFO_MAGIC)
    if info < 0 or info % 8 or len(setup) < info + BOOT_INFO_SIZE or setup.find(BOOT_INFO_MAGIC, info + 8) >= 0:
        raise PackagingError('--setup has no boot information; run make x86')
    if len(COMMAND_LINE) >= COMMAND_LINE_MAX:
        raise PackagingError('the command line is too long')
    at = info + BOOT_INFO_COMMAND_LINE
    setup[at:at + len(COMMAND_LINE)] = COMMAND_LINE
    image, entry, base, end = kernel_image(kernel)
    load, = struct.unpack_from('<I', setup, CODE32_START)
    if load + len(image) > base:
        raise PackagingError(f'the kernel at {base:#x} would overlap its bytes at {load:#x}')
    setup[SETUP_SECTS] = len(setup) // SECTOR - 1
    struct.pack_into('<I', setup, SYSSIZE, (len(image) + 15) // 16)
    struct.pack_into('<4I', setup, KERNEL_FIELDS, entry, base, len(image), end)
    return bytes(setup) + image


def data_disk(release, userdata, size=DATA_DISK_SIZE):
    """A data-only GPT disk containing a provisioned littlefs."""
    start = MIB
    regions = pc_disk.gpt(size // SECTOR, [
        (pc_disk.DATA_TYPE, pc_disk.release_guid(release, 'v86-data'), start,
         pc_disk.partition_size(size, start, len(userdata)), 'sos2-data')], pc_disk.release_guid(release, 'v86-disk'))
    regions[start] = userdata
    return regions


def disk_bytes(regions):
    image = bytearray(DATA_DISK_SIZE)
    for offset, data in regions.items():
        image[offset:offset + len(data)] = data
    return bytes(image)


def install_files(release, image, ramdisk, disk):
    """What tools/publish_pages.py publishes: the bzImage, the initrd, the
    data disk xz-compressed (a few KiB) and install.json."""
    outputs = {NAMES[0]: image, NAMES[1]: ramdisk, f'{NAMES[2]}.xz': lzma.compress(disk, preset=6)}
    outputs['install.json'] = package_pc.manifest_file(
        release, TARGETS['x86'].board, outputs,
        f'it starts in a web browser: under Setup on https://copy.sh/v86/, give {NAMES[0]} as the kernel image '
        f'(bzImage), {NAMES[1]} as the initrd and, to keep apps and data, {NAMES[2]}, uncompressed, as the hard '
        'disk image; set the memory to 2048 MB and turn ACPI on. Before leaving, save the disk with Get hard '
        'disk image and start from that file next time. Build apps in Shell. Replace the system with new '
        'files from here (docs/x86.md):',
        [f'xz -dk {NAMES[2]}.xz'])
    return outputs


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--kernel', type=Path, required=True, help='build/pc-x86/kernel.elf')
    parser.add_argument('--setup', type=Path, required=True, help='build/pc-x86/linux-boot.bin')
    parser.add_argument('--resources', type=Path, required=True, help="x86's native-web.bundle")
    parser.add_argument('--release', required=True)
    parser.add_argument('--output-dir', type=Path, required=True)
    parser.add_argument('--disk-mib', type=int, default=DATA_DISK_SIZE // MIB,
                        help='local IDE disk capacity in MiB')
    parser.add_argument('--install-dir', type=Path, help='write the release for make publish here')
    args = parser.parse_args(argv)
    try:
        kernel = args.kernel.read_bytes()
        static_executable(kernel, ELF_X86, 'the kernel', 'run make x86')
        image = bzimage(args.setup.read_bytes(), kernel)
        ramdisk = package_pc.pc_resources(args.resources.read_bytes(), args.release, 'x86')
        userdata = fresh_userdata()
        size = args.disk_mib * MIB
        disk = data_disk(args.release, userdata, size)
        args.output_dir.mkdir(parents=True, exist_ok=True)
        inputs = {args.kernel.resolve(), args.setup.resolve(), args.resources.resolve()}
        planned = [args.output_dir / name for name in NAMES]
        install_outputs = None
        if args.install_dir:
            install_outputs = install_files(args.release, image, ramdisk, disk_bytes(data_disk(args.release, userdata)))
            args.install_dir.mkdir(parents=True, exist_ok=True)
            planned.extend(args.install_dir / name for name in install_outputs)
        for output in planned:
            if output.resolve() in inputs:
                raise PackagingError(f'output {output} would overwrite an input file')
        write_outputs([(args.output_dir / NAMES[0], image), (args.output_dir / NAMES[1], ramdisk)])
        pc_disk.write_disk(args.output_dir / NAMES[2], disk, size)
        if install_outputs is not None:
            write_outputs([(args.install_dir / name, data) for name, data in install_outputs.items()])
    except (OSError, PackagingError) as error:
        sys.exit(f'package_v86: {error}')
    print('bzImage, initrd and data disk:', *(args.output_dir / name for name in NAMES))


if __name__ == '__main__':
    main()
