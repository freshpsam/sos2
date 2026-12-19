"""GPT disk images for the v86 data disk and disposable q35 SATA boots."""

from pathlib import Path
import struct
import tempfile
import uuid
import zlib

from package_pc import INSTALL_DATA, PC_IMAGE_MAGIC
from runtime_bundle import PackagingError
from targets import MIB

SECTOR = 512
GPT_ENTRIES, GPT_ENTRY = 128, 128
ESP_TYPE = uuid.UUID('c12a7328-f81f-11d2-ba4b-00a0c93ec93b')
DATA_TYPE = uuid.UUID('0f8d5c18-7f04-4af2-98d5-937c32e075a7')  # SOS2_DATA_GUID_BYTES
INSTALL_TYPE = uuid.UUID('f0053ec7-4631-456a-a2cb-633853e1276e')  # PC_INSTALL_GUID_BYTES
# Unique GUIDs derive from the release, so a build is reproducible.
GUID_NAMESPACE = uuid.UUID('67d224da-2897-4388-a45d-1e1468cc1879')
# FAT32 with one-sector clusters: 64 MiB holds the 65,525 clusters FAT32
# needs; 2026-01-01 for every timestamp.
FAT_RESERVED, FAT_COUNT, FAT_EOC = 32, 2, 0x0FFFFFFF
FAT_DATE, FAT_TIME = (2026 - 1980) << 9 | 1 << 5 | 1, 0


def gpt(total_sectors, partitions, disk_guid):
    """A protective MBR and the primary and backup GPT for partitions
    [(type, unique GUID, byte offset, size, name)], as {offset: bytes}."""
    entries = bytearray(GPT_ENTRIES * GPT_ENTRY)
    for index, (kind, unique, offset, size, name) in enumerate(partitions):
        struct.pack_into('<16s16sQQQ72s', entries, index * GPT_ENTRY, kind.bytes_le, unique.bytes_le,
                         offset // SECTOR, (offset + size) // SECTOR - 1, 0, name.encode('utf-16-le'))
    entry_sectors = len(entries) // SECTOR
    last = total_sectors - 1

    def header(current, backup, entries_lba):
        fields = struct.pack('<8sIIIIQQQQ16sQIII', b'EFI PART', 0x00010000, 92, 0, 0, current, backup,
                             2 + entry_sectors, last - 1 - entry_sectors, disk_guid.bytes_le, entries_lba,
                             GPT_ENTRIES, GPT_ENTRY, zlib.crc32(entries))
        return (fields[:16] + struct.pack('<I', zlib.crc32(fields)) + fields[20:]).ljust(SECTOR, b'\0')
    mbr = bytearray(SECTOR)
    struct.pack_into('<B3sB3sII', mbr, 446, 0, b'\x00\x02\x00', 0xee, b'\xff\xff\xff', 1,
                     min(last, 0xffffffff))
    mbr[510:] = b'\x55\xaa'
    return {0: bytes(mbr), SECTOR: header(1, last, 2), 2 * SECTOR: bytes(entries),
            (last - entry_sectors) * SECTOR: bytes(entries), last * SECTOR: header(last, 1, last - entry_sectors)}


def fat_name(name):
    base, _, extension = name.upper().partition('.')
    if not 1 <= len(base) <= 8 or len(extension) > 3:
        raise PackagingError(f'{name} is not an 8.3 name')
    return base.ljust(8).encode('ascii') + extension.ljust(3).encode('ascii')


def fat_entry(name, attributes, cluster, size=0):
    return struct.pack('<11sBBBHHHHHHHI', name, attributes, 0, 0, FAT_TIME, FAT_DATE, FAT_DATE, cluster >> 16,
                       FAT_TIME, FAT_DATE, cluster & 0xffff, size)


def fat_geometry(sectors):
    """The sectors each FAT takes and the clusters a volume of sectors holds."""
    fat_sectors = 1
    while True:
        clusters = sectors - FAT_RESERVED - FAT_COUNT * fat_sectors
        needed = (4 * (clusters + 2) + SECTOR - 1) // SECTOR
        if needed <= fat_sectors:
            return fat_sectors, clusters
        fat_sectors = needed


def fat32(sectors, hidden, files, volume_id):
    """A FAT32 volume of sectors 512-byte sectors, one per cluster, holding
    files {'EFI/BOOT/BOOTX64.EFI': data}, as {offset: bytes} within it."""
    fat_sectors, clusters = fat_geometry(sectors)
    if clusters < 65525:
        raise PackagingError('the EFI partition is too small for FAT32')
    fat = [0x0FFFFFF8, FAT_EOC, FAT_EOC]  # media, reserved, root directory
    directories = {'': 2}
    contents = {2: [fat_entry(b'SOS2 EFI   ', 0x08, 0)]}
    regions = {}
    data_start = (FAT_RESERVED + FAT_COUNT * fat_sectors) * SECTOR

    def allocate(count):
        first = len(fat)
        fat.extend(range(first + 1, first + count))
        fat.append(FAT_EOC)
        return first
    for path, data in files.items():
        parts = path.split('/')
        parent = ''
        for part in parts[:-1]:
            here = f'{parent}/{part}'.strip('/')
            if here not in directories:
                cluster = allocate(1)
                directories[here] = cluster
                above = directories[parent]
                contents[cluster] = [fat_entry(b'.          ', 0x10, cluster),
                                     fat_entry(b'..         ', 0x10, 0 if above == 2 else above)]
                contents[above].append(fat_entry(fat_name(part), 0x10, cluster))
            parent = here
        count = max(1, (len(data) + SECTOR - 1) // SECTOR)
        cluster = allocate(count)
        contents[directories[parent]].append(fat_entry(fat_name(parts[-1]), 0x20, cluster, len(data)))
        regions[data_start + (cluster - 2) * SECTOR] = data
    for cluster, entries in contents.items():
        if len(entries) > SECTOR // 32:
            raise PackagingError('a directory outgrew its cluster')
        regions[data_start + (cluster - 2) * SECTOR] = b''.join(entries)
    if len(fat) > clusters + 2:
        raise PackagingError('the files do not fit in the EFI partition')
    table = struct.pack(f'<{len(fat)}I', *fat)
    for copy in range(FAT_COUNT):
        regions[(FAT_RESERVED + copy * fat_sectors) * SECTOR] = table
    boot = bytearray(SECTOR)
    boot[:11] = b'\xeb\x58\x90MSWIN4.1'
    struct.pack_into('<HBHBHHBHHHII', boot, 11, SECTOR, 1, FAT_RESERVED, FAT_COUNT, 0, 0, 0xf8, 0, 63, 255,
                     hidden, sectors)
    struct.pack_into('<IHHIHH12sBBBI11s8s', boot, 36, fat_sectors, 0, 0, 2, 1, 6, bytes(12), 0x80, 0, 0x29,
                     volume_id, b'SOS2 EFI   ', b'FAT32   ')
    boot[510:] = b'\x55\xaa'
    info = bytearray(SECTOR)
    struct.pack_into('<I', info, 0, 0x41615252)
    struct.pack_into('<III', info, 484, 0x61417272, clusters + 2 - len(fat), len(fat))
    struct.pack_into('<I', info, 508, 0xaa550000)
    regions.update({0: bytes(boot), SECTOR: bytes(info), 6 * SECTOR: bytes(boot), 7 * SECTOR: bytes(info)})
    return regions


def release_guid(release, name):
    """A unique GUID that derives from the release, so a build is reproducible."""
    return uuid.uuid5(GUID_NAMESPACE, f'{release}/{name}')


def partition_size(disk_size, start, minimum, trailing=0):
    """Leave the trailing partitions and a whole MiB for the backup GPT."""
    reserved = start + trailing + MIB
    if disk_size % MIB or not reserved + minimum <= disk_size < 2**32 * SECTOR:
        raise PackagingError(f'disk size must be {(reserved + minimum) // MIB} to 2097151 MiB')
    return disk_size - reserved


def write_disk(path, regions, size):
    """Write a sparse disk image without exposing a partially built disk."""
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=path.parent) as staging:
        pending = Path(staging) / path.name
        with pending.open('wb') as stream:
            stream.truncate(size)
            end = 0
            for offset, data in sorted(regions.items()):
                if offset < end or offset + len(data) > size:
                    raise PackagingError('overlapping or out-of-bounds disk regions')
                stream.seek(offset)
                stream.write(data)
                end = offset + len(data)
        pending.replace(path)


# The q35 disk follows the Dell's partition order. The neighbours are empty
# placeholders so the real loader and AHCI driver have to select partition 6.
ESP_START, ESP_SIZE = MIB, 100 * MIB
SATA_START = 132 * MIB
RECOVERY_SIZE = 8 * MIB
SATA_MIN = INSTALL_DATA + 2 * MIB
SATA_GUID = release_guid('q35', 'disk')


def sata_layout(size):
    def entry(kind, offset, length, name):
        return kind, release_guid('q35', name), offset, length, name

    length = partition_size(size, SATA_START, SATA_MIN, RECOVERY_SIZE)
    return [
        entry(ESP_TYPE, ESP_START, ESP_SIZE, 'ESP'),
        entry(uuid.UUID('e3c9e316-0b5c-4db8-817d-f92df00215ae'), 101 * MIB, 16 * MIB, 'MSR'),
        entry(uuid.UUID('ebd0a0a2-b9e5-4433-87c0-68b6b72699c7'), 117 * MIB, 8 * MIB, 'Windows'),
        entry(uuid.UUID('de94bba4-06d1-4d40-a16a-bfd50179d6ac'), SATA_START + length, RECOVERY_SIZE, 'WinRE'),
        entry(uuid.UUID('0fc63daf-8483-4772-8e79-3d69d8477de4'), 125 * MIB, 7 * MIB, 'Linux'),
        entry(INSTALL_TYPE, SATA_START, length, 'sos2'),
    ]


def sata_regions(loader, partition, size):
    """Give OVMF a fresh ESP with its fallback filename and a separate SOS2 partition."""
    parts = sata_layout(size)
    if (not loader.startswith(b'MZ') or not partition.startswith(PC_IMAGE_MAGIC) or
            len(partition) != SATA_MIN):
        raise ValueError('expected the EFI loader and fresh partition from make x64')
    regions = gpt(size // SECTOR, parts, SATA_GUID)
    files = {'EFI/BOOT/BOOTX64.EFI': loader}
    for offset, data in fat32(ESP_SIZE // SECTOR, ESP_START // SECTOR, files, 1).items():
        regions[ESP_START + offset] = data
    regions[SATA_START] = partition
    return regions
