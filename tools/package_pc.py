#!/usr/bin/env python3
"""Build a fresh SATA partition and its UEFI loader for the x64 PC.

The partition starts with the boot image and an equally sized staging
slot, followed by a littlefs seed that grows on first boot. The loader
belongs on the existing ESP. No partition table is included. See docs/x64.md.
"""

import argparse
import hashlib
import json
import lzma
from pathlib import Path
import struct
import sys
import zlib

from host_tools import write_outputs
from runtime_bundle import ELF_X64, PackagingError, static_executable
from system_image import compressed_files, fresh_userdata, installed_files, update_header
from targets import TARGETS

PAGE = 4096
SYSTEM_SIZE = TARGETS['x64'].boot_limit
INSTALL_DATA = 2 * SYSTEM_SIZE
LOADER = 'SOS2X64.EFI'
PARTITION = 'sos2-partition.img'
RTWN_NOTICES = 'rtwn-notices.txt'
# include/boot/pc_image.h
PC_IMAGE_MAGIC = b'SOS2PCIM'
PC_IMAGE_VERSION = 1
PC_IMAGE_HEADER = 4096
PC_IMAGE_MAX = 62 << 20  # the staging slot's last 2 MiB: the boot control block and logs
PC_IMAGE_FIELDS = '<8sIIQQQQQII256sI'


def align(value, alignment):
    return (value + alignment - 1) & -alignment


def pc_resources(bundle, release, arch):
    """Compress the checked system resources with the release name and
    a RAM-only storage policy unless the command line names another."""
    return compressed_files(installed_files(bundle, release, arch))


def system_image(kernel, ramdisk):
    """include/boot/pc_image.h: the header, the kernel's ELF and the
    resources, each on a 4 KiB boundary."""
    static_executable(kernel, ELF_X64, 'the kernel', 'run make x64')
    command_line = b'sos2.storage=installed'
    kernel_offset = PC_IMAGE_HEADER
    ramdisk_offset = align(kernel_offset + len(kernel), PAGE)
    size = align(ramdisk_offset + len(ramdisk), PAGE)
    if size > PC_IMAGE_MAX:
        raise PackagingError(f'the system image needs {size} bytes; at most {PC_IMAGE_MAX} fit')
    fields = struct.pack(PC_IMAGE_FIELDS, PC_IMAGE_MAGIC, PC_IMAGE_VERSION, PC_IMAGE_HEADER, kernel_offset,
                         len(kernel), ramdisk_offset, len(ramdisk), size, zlib.crc32(kernel),
                         zlib.crc32(ramdisk), command_line, 0)
    header = bytearray(fields.ljust(PC_IMAGE_HEADER, b'\0'))
    struct.pack_into('<I', header, len(fields) - 4, zlib.crc32(header))
    image = bytearray(size)
    image[:PC_IMAGE_HEADER] = header
    image[kernel_offset:kernel_offset + len(kernel)] = kernel
    image[ramdisk_offset:ramdisk_offset + len(ramdisk)] = ramdisk
    return bytes(image)


def manifest_file(release, board, outputs, first_install, flash):
    """install.json: the outputs with their sizes and SHA-256s, and how a
    first install goes, for tools/publish_pages.py."""
    manifest = {'release': release, 'board': board, 'wifi_firmware': False, 'wifi_profile': False,
                'files': {name: {'bytes': len(data), 'sha256': hashlib.sha256(data).hexdigest()}
                          for name, data in outputs.items()},
                'first_install': first_install, 'flash': flash}
    return (json.dumps(manifest, indent=2) + '\n').encode('utf-8')


def install_files(release, image, partition, loader):
    """Use the same system bytes for the initial installation and for updates."""
    target = TARGETS['x64']
    # Include the driver attribution and the BSD notice from its register tables.
    rtwn = Path(__file__).resolve().parents[1] / 'third_party/rtwn'
    notice, end, _ = (rtwn / 'r21a_priv.h').read_bytes().partition(b'*/')
    if not end or b'Copyright' not in notice:
        raise PackagingError('missing rtwn register table notice')
    outputs = {PARTITION + '.xz': lzma.compress(partition, preset=6),
               LOADER: loader,
               RTWN_NOTICES: (rtwn / 'README').read_bytes() + b'\n' + notice + end + b'\n',
               target.update_file: update_header(release, image, target.board.encode()) + image}
    outputs['install.json'] = manifest_file(
        release, target.board, outputs,
        'a first install requires a new empty SOS2 partition on a GPT SATA disk and its existing EFI '
        'system partition. Back up the disk and follow docs/x64.md for preparation and boot setup. '
        'Verify both downloads and put them in the same directory. Never write the image to a whole '
        'disk or an existing installation.',
        [f'xz -dk {PARTITION}.xz', 'make build/host/install-pc',
         'sudo build/host/install-pc IMAGE_DIR NEW_PARTITION MOUNTED_ESP  # check only'])
    return outputs


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--kernel', type=Path, required=True, help='build/pc-x64/kernel.elf')
    parser.add_argument('--loader', type=Path, required=True, help='build/pc-x64/SOS2X64.EFI')
    parser.add_argument('--resources', type=Path, required=True, help="x64's native-web.bundle")
    parser.add_argument('--release', required=True)
    parser.add_argument('--output-dir', type=Path, required=True)
    parser.add_argument('--install-dir', type=Path, help='write the release for make publish here')
    args = parser.parse_args(argv)
    try:
        ramdisk = pc_resources(args.resources.read_bytes(), args.release, 'x64')
        image = system_image(args.kernel.read_bytes(), ramdisk)
        partition = image.ljust(INSTALL_DATA, b'\0') + fresh_userdata()
        loader = args.loader.read_bytes()
        args.output_dir.mkdir(parents=True, exist_ok=True)
        outputs = [(args.output_dir / PARTITION, partition), (args.output_dir / LOADER, loader)]
        if args.install_dir:
            release = install_files(args.release, image, partition, loader)
            args.install_dir.mkdir(parents=True, exist_ok=True)
            outputs.extend((args.install_dir / name, data) for name, data in release.items())
        inputs = {args.kernel.resolve(), args.loader.resolve(), args.resources.resolve()}
        for output, _ in outputs:
            if output.resolve() in inputs:
                raise PackagingError(f'output {output} would overwrite an input file')
        write_outputs(outputs)
    except (OSError, PackagingError) as error:
        sys.exit(f'package_pc: {error}')
    print('SATA partition and loader:', args.output_dir / PARTITION, args.output_dir / LOADER)


if __name__ == '__main__':
    main()
