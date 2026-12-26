"""Disk images with a GUID partition table, as {offset: bytes}."""
import struct
import uuid
import zlib

SECTOR, ENTRIES, ENTRY = 512, 128, 128
DATA = uuid.UUID('0f8d5c18-7f04-4af2-98d5-937c32e075a7')  # SOS2_DATA_GUID_BYTES


def unique(release, name):
    """A partition's or disk's GUID, which follows from the release, so that builds repeat."""
    return uuid.uuid5(uuid.UUID('67d224da-2897-4388-a45d-1e1468cc1879'), f'{release}/{name}')


def table(size, partitions, disk_guid):
    """The protective MBR and both GPTs of a disk of size bytes, for partitions given as [(type GUID, own
    GUID, byte offset, size, name)]."""
    last = size // SECTOR - 1
    entries = b''.join(struct.pack('<16s16sQQQ72s', kind.bytes_le, own.bytes_le, offset // SECTOR,
                                   (offset + length) // SECTOR - 1, 0, name.encode('utf-16-le'))
                       for kind, own, offset, length, name in partitions).ljust(ENTRIES * ENTRY, b'\0')
    table_sectors = len(entries) // SECTOR

    def header(here, other, entries_at):
        fields = struct.pack('<8sIIIIQQQQ16sQIII', b'EFI PART', 0x00010000, 92, 0, 0, here, other, 2 + table_sectors,
                             last - 1 - table_sectors, disk_guid.bytes_le, entries_at, ENTRIES, ENTRY,
                             zlib.crc32(entries))
        return (fields[:16] + struct.pack('<I', zlib.crc32(fields)) + fields[20:]).ljust(SECTOR, b'\0')
    mbr = bytearray(SECTOR)
    struct.pack_into('<B3sB3sII', mbr, 446, 0, b'\x00\x02\x00', 0xee, b'\xff\xff\xff', 1, min(last, 0xffffffff))
    mbr[510:] = b'\x55\xaa'
    return {0: bytes(mbr), SECTOR: header(1, last, 2), 2 * SECTOR: entries,
            (last - table_sectors) * SECTOR: entries, last * SECTOR: header(last, 1, last - table_sectors)}


def write(path, regions, size):
    """Write a disk image, its empty parts as holes."""
    with path.open('wb') as stream:
        stream.truncate(size)
        for offset, data in regions.items():
            stream.seek(offset)
            stream.write(data)
