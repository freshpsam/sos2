#include "nexus5.h"
#include "platform.h"
#include "storage/disk_partition.h"
#include "storage/storage.h"
#include "wire.h"

/* Android's system partition, which SOS2 reads and never writes: the audio
 * DSP's firmware (adsp.c), and Wi-Fi's when the image carries none
 * (bcm4339.c).
 *
 * It is ext4 as make_ext4fs and Linux lay it out (fs/ext4/ext4.h,
 * ext4_extents.h), with blocks of 1 to 4 KiB and files in extents: the
 * superblock 1024 bytes in; each group's descriptor, after the block that
 * holds the superblock, with the group's inode table; an inode's mode, size,
 * flags and its extent tree's root in i_block, where each node is a header
 * and either index entries (the first logical block below each child) or
 * extents (a run of logical blocks at a physical one); directories as chains
 * of entries, read linearly (a hashed one's index blocks read as empty
 * entries). Anything else is refused, as is every offset, length and count
 * the disk gives that does not fit. Metadata passes through one block
 * buffer, one block at a time. */
enum {
    SUPERBLOCK = 1024,
    MAGIC = 0xef53,
    INCOMPAT_FILETYPE = 0x2,
    INCOMPAT_RECOVER = 0x4,
    INCOMPAT_EXTENTS = 0x40,
    INCOMPAT_64BIT = 0x80,
    INCOMPAT_FLEX_BG = 0x200,
    /* The rest change where data lies (meta_bg, inline data) or how it reads
     * (compression, encryption, case folding): refused. */
    INCOMPAT_KNOWN =
        INCOMPAT_FILETYPE | INCOMPAT_RECOVER | INCOMPAT_EXTENTS | INCOMPAT_64BIT | INCOMPAT_FLEX_BG,
    ROOT_INODE = 2,
    EXTENTS_FL = 0x80000,
    INLINE_DATA_FL = 0x10000000,
    EXTENT_MAGIC = 0xf30a,
    EXTENT_ENTRY = 12,
    UNWRITTEN = 32768,
    MAX_BLOCK = 4096,
    MAX_DEPTH = 5,
    TYPE = 0xf000,
    DIRECTORY = 0x4000,
    /* Far past any /system directory's; a size beyond it is corrupt, and
     * walking it would read block after block. */
    DIRECTORY_MAX = 4 * 1024 * 1024,
    REGULAR = 0x8000,
    NAME_MAX = 255,
    PATH_DEPTH = 40 /* components in a path */
};

static struct disk_partition partition;
static bool mounted;
static uint64_t blocks, descriptors; /* the group descriptors' first block */
static uint32_t block_size, inodes, inodes_per_group, inode_size, desc_size;
static uint8_t block[MAX_BLOCK] __attribute__((aligned(8)));

static bool read_disk_sector(void *, uint64_t sector, void *data) {
    return disk_driver.transfer(false, sector, data, 1);
}

static bool read_sectors(uint64_t sector, uint32_t count, void *data) {
    for (uint32_t n; count; count -= n, sector += n, data = (uint8_t *)data + n * 512) {
        n = count < disk_driver.at_once ? count : disk_driver.at_once;
        if (!disk_driver.transfer(false, partition.start + sector, data, n)) return false;
    }
    return true;
}

/* count blocks from number into data, inside the volume, which mount checks
 * against its partition. */
static bool read_blocks(uint64_t number, uint32_t count, void *data) {
    uint32_t sectors = block_size / 512;
    return count && number < blocks && count <= blocks - number &&
           read_sectors(number * sectors, count * sectors, data);
}

/* On first use. */
static bool mount(void) {
    if (mounted) return true;
    uint64_t disk;
    if (!disk_driver.adopt(nexus5_devices(), &disk) ||
        !disk_partition_named(read_disk_sector, 0, disk, "system", &partition) ||
        partition.sectors < 4 || !read_sectors(SUPERBLOCK / 512, 2, block))
        return false;
    const uint8_t *s = block;
    uint32_t log = le32(s + 24), incompat = le32(s + 96), revision = le32(s + 76);
    if (le16(s + 56) != MAGIC || log > 2 || (incompat & ~(uint32_t)INCOMPAT_KNOWN) ||
        !(incompat & INCOMPAT_EXTENTS))
        return false;
    block_size = 1024u << log;
    blocks = le32(s + 4);
    if (incompat & INCOMPAT_64BIT) blocks |= (uint64_t)le32(s + 0x150) << 32;
    inodes = le32(s);
    inodes_per_group = le32(s + 40);
    inode_size = revision ? le16(s + 88) : 128;
    desc_size = incompat & INCOMPAT_64BIT ? le16(s + 254) : 32;
    uint32_t first = le32(s + 20), per_group = le32(s + 32);
    if (!blocks || blocks > partition.sectors / (block_size / 512) || !per_group ||
        !inodes_per_group || first >= blocks || inode_size < 128 || inode_size > 512 ||
        (inode_size & (inode_size - 1)) || desc_size < 32 || desc_size > block_size ||
        (desc_size & (desc_size - 1)) || ((incompat & INCOMPAT_64BIT) && desc_size < 64))
        return false;
    uint64_t count = (blocks - first + per_group - 1) / per_group;
    if (count > UINT32_MAX / inodes_per_group || count * inodes_per_group < inodes) return false;
    descriptors = first + 1;
    return mounted = true;
}

/* An inode's mode, size, flags and extent root. */
static bool inode(uint32_t number, struct nexus5_file *out) {
    if (!number || number > inodes) return false;
    uint32_t group = (number - 1) / inodes_per_group, index = (number - 1) % inodes_per_group;
    uint64_t at = (uint64_t)group * desc_size;
    if (!read_blocks(descriptors + at / block_size, 1, block)) return false;
    const uint8_t *d = block + at % block_size;
    uint64_t table = le32(d + 8);
    if (desc_size >= 64) table |= (uint64_t)le32(d + 0x28) << 32;
    uint64_t byte = (uint64_t)index * inode_size;
    uint64_t number_block = table + byte / block_size;
    if (number_block < table || !read_blocks(number_block, 1, block)) return false;
    const uint8_t *i = block + byte % block_size;
    uint32_t flags = le32(i + 32);
    if (!(flags & EXTENTS_FL) || (flags & INLINE_DATA_FL)) return false;
    uint16_t mode = le16(i);
    uint64_t size = le32(i + 4);
    if ((mode & TYPE) == REGULAR) size |= (uint64_t)le32(i + 108) << 32;
    *out = (struct nexus5_file){.size = size, .mode = mode};
    memcpy(out->root, i + 40, sizeof(out->root));
    return true;
}

/* The physical block of a logical one (*hole: none, reads as zeros), and
 * how many follow it in the same run, from the extent tree. */
static bool map(const struct nexus5_file *f, uint32_t logical, uint64_t *physical, uint32_t *run,
                bool *hole) {
    const uint8_t *node = f->root;
    uint32_t size = sizeof(f->root);
    int expected = -1;
    for (unsigned level = 0; level <= MAX_DEPTH; ++level) {
        unsigned entries = le16(node + 2), depth = le16(node + 6);
        if (le16(node) != EXTENT_MAGIC || entries > (size - 12) / EXTENT_ENTRY ||
            depth > MAX_DEPTH || (expected >= 0 && depth != (unsigned)expected))
            return false;
        const uint8_t *entry = node + 12;
        if (!depth) {
            uint32_t next = UINT32_MAX;
            for (unsigned i = 0; i < entries; ++i, entry += EXTENT_ENTRY) {
                uint32_t first = le32(entry), length = le16(entry + 4);
                bool unwritten = length > UNWRITTEN;
                if (unwritten) length -= UNWRITTEN;
                if (logical < first) {
                    if (first < next) next = first;
                    continue;
                }
                if (logical - first >= length) continue;
                uint64_t start =
                    ((uint64_t)le16(entry + 6) << 32 | le32(entry + 8)) + (logical - first);
                *run = length - (logical - first);
                *hole = unwritten;
                *physical = start;
                return unwritten || (start < blocks && *run <= blocks - start);
            }
            *hole = true;
            *run = next == UINT32_MAX ? 1 : next - logical;
            *physical = 0;
            return true;
        }
        /* The last child whose first block is at or below logical. */
        const uint8_t *child = 0;
        for (unsigned i = 0; i < entries; ++i, entry += EXTENT_ENTRY)
            if (le32(entry) <= logical) child = entry;
        if (!child) {
            *hole = true;
            *run = 1;
            *physical = 0;
            return true;
        }
        uint64_t leaf = (uint64_t)le16(child + 8) << 32 | le32(child + 4);
        if (!read_blocks(leaf, 1, block)) return false;
        node = block;
        size = block_size;
        expected = (int)depth - 1;
    }
    return false;
}

/* The inode of name in a directory, by a linear walk of its entries. */
static bool lookup(const struct nexus5_file *dir, const char *name, size_t length,
                   uint32_t *found) {
    if ((dir->mode & TYPE) != DIRECTORY || dir->size > DIRECTORY_MAX) return false;
    uint32_t count = (uint32_t)((dir->size + block_size - 1) / block_size);
    for (uint32_t b = 0; b < count; ++b) {
        uint64_t physical;
        uint32_t run;
        bool hole;
        /* A directory has no holes: one is a corrupt size or extent tree. */
        if (!map(dir, b, &physical, &run, &hole) || hole) return false;
        if (!read_blocks(physical, 1, block)) return false;
        for (uint32_t at = 0; at + 8 <= block_size;) {
            const uint8_t *e = block + at;
            uint32_t number = le32(e), record = le16(e + 4), name_length = e[6];
            if (record < 8 || (record & 3) || record > block_size - at) return false;
            if (number && name_length == length && 8 + name_length <= record &&
                !memcmp(e + 8, name, length)) {
                *found = number;
                return true;
            }
            at += record;
        }
    }
    return false;
}

bool nexus5_system_open(const char *path, struct nexus5_file *out) {
    if (!mount() || *path != '/') return false;
    struct nexus5_file at;
    if (!inode(ROOT_INODE, &at)) return false;
    for (unsigned depth = 0; *path; ++depth) {
        while (*path == '/') ++path;
        if (!*path) break;
        size_t length = 0;
        while (path[length] && path[length] != '/') ++length;
        uint32_t number;
        if (depth >= PATH_DEPTH || length > NAME_MAX || !lookup(&at, path, length, &number) ||
            !inode(number, &at))
            return false;
        path += length;
    }
    if ((at.mode & TYPE) != REGULAR) return false;
    *out = at;
    return true;
}

bool nexus5_system_read(const struct nexus5_file *f, uint64_t offset, void *data, size_t count) {
    uint8_t *out = data;
    if (((uintptr_t)out & 3) || (offset & 3) || offset > f->size || count > f->size - offset ||
        (f->size && (f->size - 1) / block_size >= UINT32_MAX))
        return false;
    while (count) {
        uint32_t logical = (uint32_t)(offset / block_size), within = offset % block_size;
        uint64_t physical;
        uint32_t run;
        bool hole;
        if (!map(f, logical, &physical, &run, &hole)) return false;
        if (!within && count >= block_size) {
            /* Whole blocks, straight into data: at most 1 MiB a read. */
            uint32_t n = (uint32_t)(count / block_size), most = (1u << 20) / block_size;
            if (n > run) n = run;
            if (n > most) n = most;
            size_t bytes = (size_t)n * block_size;
            if (hole) memset(out, 0, bytes);
            else if (!read_blocks(physical, n, out)) return false;
            out += bytes;
            offset += bytes;
            count -= bytes;
            continue;
        }
        size_t n = block_size - within;
        if (n > count) n = count;
        if (hole) memset(out, 0, n);
        else {
            if (!read_blocks(physical, 1, block)) return false;
            memcpy(out, block + within, n);
        }
        out += n;
        offset += n;
        count -= n;
    }
    return true;
}
