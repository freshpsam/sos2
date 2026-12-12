#!/usr/bin/env python3
"""Check GPT rejections and optionally boot a disposable SATA disk with QEMU."""
import argparse
import ctypes as c
import hashlib
import lzma
from pathlib import Path
import struct
import subprocess
import tempfile
import time
import uuid

import pc_disk as pc
from package_pc import INSTALL_DATA, LOADER, PARTITION, PC_IMAGE_FIELDS, SYSTEM_SIZE
import publish_pages
from system_image import UPDATE_HEADER, update_header
from targets import PAGES, TARGETS
import run_qemu

M = pc.MIB
SIZE = 397 * M
SECTORS = SIZE // pc.SECTOR
START = pc.SATA_START // pc.SECTOR
DISK = pc.SATA_GUID
PARTS = pc.sata_layout(SIZE)


def check_gpt(tmp):
    library = tmp / 'disk.so'
    subprocess.run(['cc', '-std=c11', '-shared', '-fPIC', '-Iinclude', '-Iarch/x64/include',
                    'kernel/protection/disk_partition.c', 'kernel/protection/sha256.c',
                    '-o', library], check=True)
    find = c.CDLL(str(library)).disk_partition_install
    reader = c.CFUNCTYPE(c.c_bool, c.c_void_p, c.c_uint64, c.c_void_p)
    find.argtypes = [reader, c.c_void_p, c.c_uint64, c.c_char_p, c.c_uint32, c.POINTER(c.c_uint64)]
    find.restype = c.c_bool

    def check(name, parts=PARTS, guid=DISK, first=START, corrupt=None, ok=False):
        sectors = {off // 512 + i // 512: data[i:i+512]
                   for off, data in pc.gpt(SECTORS, parts, DISK).items()
                   for i in range(0, len(data), 512)}
        if corrupt is not None:
            data = bytearray(sectors[corrupt])
            data[466 if not corrupt else 16] ^= 1
            sectors[corrupt] = bytes(data)

        @reader
        def read(_, sector, dest):
            if sector not in sectors:
                return False
            c.memmove(dest, sectors[sector], 512)
            return True

        result = (c.c_uint64 * 2)()
        found = find(read, None, SECTORS, guid.bytes_le, first, result)
        if found != ok or tuple(result) != ((START, 256*2048) if ok else (0, 0)):
            raise AssertionError(name)

    check('valid', ok=True)
    check('missing', PARTS[:-1])
    check('wrong disk', guid=uuid.uuid4())
    check('wrong LBA', first=START + 8)
    for n in (0, 1, 2, SECTORS - 33, SECTORS - 1):
        check(f'corrupt MBR/GPT sector {n}', corrupt=n)
    for field, value in enumerate((pc.DATA_TYPE, PARTS[0][1], 131*M, 129*M, 'SOS2')):
        entry = list(PARTS[-1])
        entry[field] = value
        check(f'wrong field {field}', PARTS[:-1] + [entry], first=entry[2] // 512)
    check('ambiguous system', PARTS + [(pc.DATA_TYPE, uuid.uuid4(), 396*M, M//2, 'sos2-system')])
    check('two SOS2 partitions', PARTS + [(pc.INSTALL_TYPE, uuid.uuid4(), 396*M, M//2, 'sos2')])
    print('PC partition checks passed')


def check_release(images, release):
    """Check the public files with the publisher, without contacting Pages."""
    target = TARGETS['x64']
    manifest, files = publish_pages.load(release, wired=True)
    publish_pages.check_updater(PAGES, target.name, target.catalog, manifest)
    if files[LOADER] != (images / LOADER).read_bytes():
        raise AssertionError('release EFI differs from local EFI')
    image = (images / PARTITION).read_bytes()
    if lzma.decompress(files[PARTITION + '.xz']) != image:
        raise AssertionError('release partition differs from local partition')
    _, _, _, _, _, _, _, size, _, _, command, _ = struct.unpack_from(PC_IMAGE_FIELDS, image)
    if (not 0 < size <= SYSTEM_SIZE or command.rstrip(b'\0') != b'sos2.storage=installed' or
            any(image[size:INSTALL_DATA])):
        raise AssertionError('incorrect system header, padding or staging area')
    update = files[target.update_file]
    expected = update_header(manifest['release'], image[:size], target.board.encode())
    if update[:UPDATE_HEADER] != expected or update[UPDATE_HEADER:] != image[:size]:
        raise AssertionError('update must contain exactly the installed system image')
    print('PC release passed. The install files and update match the local build.')


def boot(tmp, images):
    image = (images / PARTITION).read_bytes()
    regions = pc.sata_regions((images / LOADER).read_bytes(), image, SIZE)
    regions[pc.SATA_START - pc.SECTOR] = b'L' * pc.SECTOR
    regions[pc.SATA_START + PARTS[-1][3]] = b'W' * pc.SECTOR
    disk = tmp / 'dell.img'
    pc.write_disk(disk, regions, SIZE)

    def hashes():
        with disk.open('rb') as f:
            return [hashlib.sha256(f.read(size*M)).digest() for size in (132, 128, 128, 9)]

    before = hashes()
    cmd = run_qemu.pc_command(disk, display='none', audio='none', cpus=2)
    cmd[cmd.index('-monitor') + 1] = 'stdio'
    # Grow the seed volume. Monitor the superblocks, then give the desktop
    # time to finish startup. All writes must be inside the data area.
    with subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL) as vm:
        try:
            with disk.open('rb', buffering=0) as f:
                for _ in range(120):
                    if vm.poll() is not None:
                        raise RuntimeError('QEMU exited during boot')
                    f.seek(pc.SATA_START + INSTALL_DATA)
                    if f.read(8192) != image[INSTALL_DATA:INSTALL_DATA+8192]:
                        break
                    time.sleep(1)
                else:
                    raise RuntimeError('no littlefs growth after two minutes')
            time.sleep(5)
            vm.communicate(b'quit\n', timeout=10)
        finally:
            if vm.poll() is None:
                vm.kill()
    after = hashes()
    if [i for i in range(4) if before[i] != after[i]] != [2]:
        raise AssertionError('writes outside the SOS2 data area or no persistent writes')
    print('OVMF/AHCI boot passed. Only SOS2 data changed.')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--boot', type=Path, metavar='IMAGE_DIR', help='also test SATA boot in QEMU')
    parser.add_argument('--release', type=Path, metavar='INSTALL_DIR', help='compare the release to --boot')
    args = parser.parse_args()
    if args.release and not args.boot:
        parser.error('--release requires --boot')
    with tempfile.TemporaryDirectory() as directory:
        check_gpt(Path(directory))
        if args.release:
            check_release(args.boot, args.release)
        if args.boot:
            boot(Path(directory), args.boot)
