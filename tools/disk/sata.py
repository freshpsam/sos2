"""A SATA disk for QEMU's PC (tools/qemu.py): make x64's files, partitioned as on the Dell, whose
other systems' partitions are empty here, so that the loader and the AHCI driver have to find
the sixth."""
import struct
import uuid

from tools.disk import gpt
from tools.disk.gpt import SECTOR
from tools.package.x64 import LOADER, PARTITION
from tools.targets import MIB

ESP_START, ESP_SIZE, SYSTEM_START, RECOVERY_SIZE = MIB, 100 * MIB, 132 * MIB, 8 * MIB
# FAT32 with a sector to a cluster, which needs 65,525 clusters, about 32 MiB.
RESERVED, FATS, END = 32, 2, 0x0fffffff
ROOT, EFI, BOOT, FILE = range(2, 6)  # clusters
DATE = (2026 - 1980) << 9 | 1 << 5 | 1


def fat32(loader):
    """The EFI system partition, with the loader as EFI/BOOT/BOOTX64.EFI, which firmware starts by
    itself."""
    sectors, fat_sectors = ESP_SIZE // SECTOR, 1
    while 4 * (sectors - RESERVED - FATS * fat_sectors + 2) > fat_sectors * SECTOR:
        fat_sectors += 1
    clusters = sectors - RESERVED - FATS * fat_sectors
    count = (len(loader) + SECTOR - 1) // SECTOR
    table = struct.pack(f'<{FILE + count}I', 0x0ffffff8, *[END] * 4, *range(FILE + 1, FILE + count), END)

    def entry(name, attributes, cluster, size=0):
        return struct.pack('<11sBBBHHHHHHHI', name, attributes, 0, 0, 0, DATE, DATE, cluster >> 16, 0, DATE,
                           cluster & 0xffff, size)

    def folder(cluster, above, *entries):
        return entry(b'.          ', 0x10, cluster) + entry(b'..         ', 0x10, above) + b''.join(entries)

    boot = bytearray(SECTOR)
    boot[:11] = b'\xeb\x58\x90MSWIN4.1'
    struct.pack_into('<HBHBHHBHHHII', boot, 11, SECTOR, 1, RESERVED, FATS, 0, 0, 0xf8, 0, 63, 255,
                     ESP_START // SECTOR, sectors)
    struct.pack_into('<IHHIHH12sBBBI11s8s', boot, 36, fat_sectors, 0, 0, ROOT, 1, 6, bytes(12), 0x80, 0, 0x29, 1,
                     b'SOS2 EFI   ', b'FAT32   ')
    info = bytearray(SECTOR)
    struct.pack_into('<I', info, 0, 0x41615252)
    struct.pack_into('<III', info, 484, 0x61417272, clusters + 2 - FILE - count, FILE + count)
    boot[510:] = info[510:] = b'\x55\xaa'
    data = {ROOT: entry(b'SOS2 EFI   ', 0x08, 0) + entry(b'EFI        ', 0x10, EFI),
            EFI: folder(EFI, 0, entry(b'BOOT       ', 0x10, BOOT)),
            BOOT: folder(BOOT, EFI, entry(b'BOOTX64 EFI', 0x20, FILE, len(loader))), FILE: loader}
    first = RESERVED + FATS * fat_sectors - ROOT
    return {sector * SECTOR: bytes(content) for sector, content in (
        (0, boot), (1, info), (6, boot), (7, info), *((RESERVED + copy * fat_sectors, table) for copy in range(FATS)),
        *((first + cluster, content) for cluster, content in data.items()))}


def write(path, images, mib):
    """Write a disk of so many MiB from the folder make x64 fills."""
    loader, partition = ((images/name).read_bytes() for name in (LOADER, PARTITION))
    length = mib * MIB - SYSTEM_START - RECOVERY_SIZE - MIB  # the last one for the second GPT
    if length < len(partition):
        raise ValueError(f'the disk needs {(SYSTEM_START + len(partition) + RECOVERY_SIZE) // MIB + 1} MiB')
    parts = [(uuid.UUID(kind), gpt.unique('q35', name), start, size, name) for kind, start, size, name in (
        ('c12a7328-f81f-11d2-ba4b-00a0c93ec93b', ESP_START, ESP_SIZE, 'ESP'),
        ('e3c9e316-0b5c-4db8-817d-f92df00215ae', 101 * MIB, 16 * MIB, 'MSR'),
        ('ebd0a0a2-b9e5-4433-87c0-68b6b72699c7', 117 * MIB, 8 * MIB, 'Windows'),
        ('de94bba4-06d1-4d40-a16a-bfd50179d6ac', SYSTEM_START + length, RECOVERY_SIZE, 'WinRE'),
        ('0fc63daf-8483-4772-8e79-3d69d8477de4', 125 * MIB, 7 * MIB, 'Linux'),
        ('f0053ec7-4631-456a-a2cb-633853e1276e', SYSTEM_START, length, 'sos2'))]  # PC_INSTALL_GUID_BYTES
    regions = gpt.table(mib * MIB, parts, gpt.unique('q35', 'disk'))
    regions |= {ESP_START + offset: data for offset, data in fat32(loader).items()}
    gpt.write(path, regions | {SYSTEM_START: partition}, mib * MIB)
