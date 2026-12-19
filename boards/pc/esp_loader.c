/* Replace SOS2's UEFI loader, EFI/SOS2/SOS2X64.EFI on the installed disk's
 * EFI system partition, so that a PC no one can reach in person still takes
 * a new one. Only FAT16 and FAT32 on 512-byte sectors, every FAT mirrored,
 * as Windows, Linux and firmware make an ESP. The file is never rewritten
 * in place: its new bytes go to free clusters, which are linked in every
 * FAT, written and read back; then one sector, the directory entry's,
 * points the file at them, and the old clusters are freed. Interrupted
 * anywhere, the ESP holds the old file or the new one, and at worst
 * clusters no file uses, which fsck reclaims. No other file, name or
 * timestamp changes; FAT32's free count follows. */
#include "pc.h"
#include "emmc_store.h"
#include "kernel_io.h"
#include "page_alloc.h"
#include "platform.h"
#include "vm.h"
#include "wire.h"

enum { SECTOR = 512, CHAIN_MAX = 2048, EFI_APPLICATION = 10 };

static struct {
    uint32_t cluster_sectors, fat_start, fat_sectors, fats, root_start, root_sectors,
        data_start, clusters, root_cluster, fsinfo;
    bool fat32;
} fs;
static uint8_t sector[SECTOR], fat_sector[SECTOR];
static uint32_t fat_cached;
static uint8_t *cluster; /* one cluster's bytes, while installing */
static uint32_t old_chain[CHAIN_MAX], new_chain[CHAIN_MAX];

/* The boot sector's BPB, as Microsoft's FAT specification reads it: the
 * type from the count of clusters alone. */
static const char *mount(void) {
    if (!ahci_esp_sectors()) return "no EFI system partition on the SOS2 disk";
    if (!ahci_esp_read(0, sector, 1)) return "the EFI system partition cannot be read";
    uint32_t bytes = le16(sector + 11), per = sector[13], reserved = le16(sector + 14),
             fats = sector[16], root_entries = le16(sector + 17), total = le16(sector + 19),
             fat_size = le16(sector + 22);
    if (!total) total = le32(sector + 32);
    if (!fat_size) fat_size = le32(sector + 36);
    if (sector[510] != 0x55 || sector[511] != 0xaa || bytes != SECTOR || !per ||
        (per & (per - 1)) || !reserved || !fats || fats > 4 || !fat_size ||
        total > ahci_esp_sectors())
        return "the EFI system partition is not FAT on 512-byte sectors";
    uint32_t root_sectors = (root_entries * 32 + SECTOR - 1) / SECTOR;
    uint64_t data = (uint64_t)reserved + (uint64_t)fats * fat_size + root_sectors;
    if (data >= total) return "the EFI system partition's FAT is damaged";
    uint32_t clusters = (uint32_t)((total - data) / per);
    fat_cached = UINT32_MAX;
    fs = (__typeof__(fs)){.cluster_sectors = per, .fat_start = reserved, .fat_sectors = fat_size,
                          .fats = fats, .root_start = reserved + fats * fat_size,
                          .root_sectors = root_sectors, .data_start = (uint32_t)data,
                          .clusters = clusters, .fat32 = clusters >= 65525};
    if (clusters < 4085) return "the EFI system partition is FAT12";
    uint64_t needed = ((uint64_t)clusters + 2) * (fs.fat32 ? 4 : 2);
    if (needed > (uint64_t)fat_size * SECTOR) return "the EFI system partition's FAT is too small";
    if (fs.fat32) {
        /* Bit 7 of BPB_ExtFlags: only one FAT in use. */
        if (root_entries || (le16(sector + 40) & 0x80) || le16(sector + 42))
            return "the EFI system partition's FAT32 is not mirrored";
        fs.root_cluster = le32(sector + 44);
        fs.fsinfo = le16(sector + 48);
        if (fs.root_cluster < 2 || fs.root_cluster >= clusters + 2)
            return "the EFI system partition's root is damaged";
    } else if (!root_entries) {
        return "the EFI system partition's root is damaged";
    }
    return 0;
}

static bool fat_get(uint32_t index, uint32_t *value) {
    uint32_t offset = index * (fs.fat32 ? 4 : 2), at = fs.fat_start + offset / SECTOR;
    if (at != fat_cached) {
        fat_cached = UINT32_MAX;
        if (!ahci_esp_read(at, fat_sector, 1)) return false;
        fat_cached = at;
    }
    const uint8_t *p = fat_sector + offset % SECTOR;
    *value = fs.fat32 ? le32(p) & 0x0fffffff : le16(p);
    return true;
}

/* In every FAT; FAT32 keeps an entry's top four bits. */
static bool fat_set(uint32_t index, uint32_t value) {
    uint32_t offset = index * (fs.fat32 ? 4 : 2);
    fat_cached = UINT32_MAX;
    for (uint32_t i = 0; i < fs.fats; ++i) {
        uint32_t at = fs.fat_start + i * fs.fat_sectors + offset / SECTOR;
        if (!ahci_esp_read(at, sector, 1)) return false;
        uint8_t *p = sector + offset % SECTOR;
        if (fs.fat32) put32(p, (le32(p) & 0xf0000000) | (value & 0x0fffffff));
        else put16(p, (uint16_t)value);
        if (!ahci_esp_write(at, sector, 1)) return false;
    }
    return true;
}

static bool chain_end(uint32_t value) { return value >= (fs.fat32 ? 0x0ffffff8u : 0xfff8u); }

static bool cluster_valid(uint32_t c) { return c >= 2 && c < fs.clusters + 2; }

static uint32_t first_sector(uint32_t c) { return fs.data_start + (c - 2) * fs.cluster_sectors; }

/* A file's or directory's clusters in order, in old_chain. */
static const char *chain(uint32_t first, uint32_t *count) {
    *count = 0;
    for (uint32_t c = first; first;) {
        if (!cluster_valid(c) || *count == CHAIN_MAX) return "a FAT chain is damaged or too long";
        old_chain[(*count)++] = c;
        uint32_t next;
        if (!fat_get(c, &next)) return "the FAT cannot be read";
        if (chain_end(next)) break;
        c = next;
    }
    return 0;
}

static bool name_is(const uint8_t *entry, const char name[11]) {
    for (unsigned i = 0; i < 11; ++i) {
        uint8_t c = entry[i];
        if (c >= 'a' && c <= 'z') c = (uint8_t)(c - 'a' + 'A');
        if (c != (uint8_t)name[i]) return false;
    }
    return true;
}

/* The short entry named name in the directory at cluster dir (0: FAT16's
 * root): its 32 bytes, and the sector and offset holding them. */
static const char *find(uint32_t dir, const char name[11], uint8_t entry[32], uint32_t *at,
                        unsigned *offset) {
    uint32_t clusters = 0;
    if (dir && chain(dir, &clusters)) return "a directory is damaged";
    uint32_t sectors = dir ? clusters * fs.cluster_sectors : fs.root_sectors;
    for (uint32_t i = 0; i < sectors; ++i) {
        uint32_t s = dir ? first_sector(old_chain[i / fs.cluster_sectors]) + i % fs.cluster_sectors
                         : fs.root_start + i;
        if (!ahci_esp_read(s, sector, 1)) return "a directory cannot be read";
        for (unsigned o = 0; o < SECTOR; o += 32) {
            const uint8_t *p = sector + o;
            if (!p[0]) return "EFI/SOS2/SOS2X64.EFI is not on the EFI system partition";
            if (p[0] == 0xe5 || (p[11] & 0x3f) == 0x0f || (p[11] & 0x08) || !name_is(p, name))
                continue;
            memcpy(entry, p, 32);
            *at = s;
            *offset = o;
            return 0;
        }
        kernel_io_wait();
    }
    return "EFI/SOS2/SOS2X64.EFI is not on the EFI system partition";
}

static uint32_t entry_cluster(const uint8_t *entry) {
    return (fs.fat32 ? (uint32_t)le16(entry + 20) << 16 : 0) | le16(entry + 26);
}

/* An x64 UEFI application: PE32+, AMD64, subsystem EFI application. */
static bool pe_valid(const uint8_t *file, uint32_t size) {
    if (size < SECTOR || file[0] != 'M' || file[1] != 'Z') return false;
    uint32_t pe = le32(file + 0x3c);
    return pe <= size - 24 - 72 && !memcmp(file + pe, "PE\0\0", 4) &&
           le16(file + pe + 4) == 0x8664 && le16(file + pe + 20) >= 72 &&
           le16(file + pe + 24) == 0x20b && le16(file + pe + 24 + 68) == EFI_APPLICATION;
}

/* need free clusters, lowest first, linked in order in every FAT. */
static const char *allocate(uint32_t need) {
    uint32_t found = 0;
    for (uint32_t c = 2; c < fs.clusters + 2 && found < need; ++c) {
        uint32_t value;
        if (!fat_get(c, &value)) return "the FAT cannot be read";
        if (!value) new_chain[found++] = c;
        if (!(c % 1024)) kernel_io_wait();
    }
    if (found < need) return "the EFI system partition is full";
    uint32_t end = fs.fat32 ? 0x0fffffff : 0xffff;
    for (uint32_t i = need; i-- > 0;)
        if (!fat_set(new_chain[i], i + 1 < need ? new_chain[i + 1] : end))
            return "the FAT cannot be written";
    return 0;
}

/* FAT32's FSInfo free count, when it keeps one. */
static void free_count_add(int32_t change) {
    if (!fs.fat32 || !fs.fsinfo || !ahci_esp_read(fs.fsinfo, sector, 1) ||
        le32(sector) != 0x41615252 || le32(sector + 484) != 0x61417272 ||
        le32(sector + 508) != 0xaa550000 || le32(sector + 488) == UINT32_MAX)
        return;
    put32(sector + 488, le32(sector + 488) + (uint32_t)change);
    (void)ahci_esp_write(fs.fsinfo, sector, 1);
}

/* The file's bytes in its i-th cluster. */
static uint32_t in_cluster(uint32_t i, uint32_t size, uint32_t cluster_bytes) {
    uint32_t from = i * cluster_bytes;
    return size - from < cluster_bytes ? size - from : cluster_bytes;
}

static const char *install(const uint8_t *bytes, uint32_t size) {
    const char *problem;
    uint8_t entry[32];
    uint32_t at = 0, dir = fs.fat32 ? fs.root_cluster : 0;
    unsigned offset = 0;
    static const char *const path[3] = {"EFI        ", "SOS2       ", "SOS2X64 EFI"};
    for (unsigned i = 0; i < 3; ++i) {
        if ((problem = find(dir, path[i], entry, &at, &offset))) return problem;
        bool folder = (entry[11] & 0x10) != 0;
        if (folder != (i < 2)) return "EFI/SOS2/SOS2X64.EFI is not a file";
        dir = entry_cluster(entry);
        if (i < 2 && !cluster_valid(dir)) return "a directory is damaged";
    }
    uint32_t old_count;
    if ((problem = chain(dir, &old_count))) return problem;
    uint32_t cluster_bytes = fs.cluster_sectors * SECTOR;
    uint32_t need = (size + cluster_bytes - 1) / cluster_bytes;
    if (need > CHAIN_MAX) return "the loader is too large for the partition's clusters";
    if ((problem = allocate(need))) return problem;
    for (uint32_t i = 0; i < need; ++i) {
        memset(cluster, 0, cluster_bytes);
        memcpy(cluster, bytes + i * cluster_bytes, in_cluster(i, size, cluster_bytes));
        if (!ahci_esp_write(first_sector(new_chain[i]), cluster, fs.cluster_sectors))
            return "the EFI system partition cannot be written";
        kernel_io_wait();
    }
    if (!emmc_card.flush()) return "the disk did not flush";
    for (uint32_t i = 0; i < need; ++i) {
        if (!ahci_esp_read(first_sector(new_chain[i]), cluster, fs.cluster_sectors) ||
            memcmp(cluster, bytes + i * cluster_bytes, in_cluster(i, size, cluster_bytes)))
            return "the new loader did not read back";
        kernel_io_wait();
    }
    /* The one write that switches files. */
    if (!ahci_esp_read(at, sector, 1) || memcmp(sector + offset, entry, 32))
        return "the loader's directory changed";
    if (fs.fat32) put16(sector + offset + 20, (uint16_t)(new_chain[0] >> 16));
    put16(sector + offset + 26, (uint16_t)new_chain[0]);
    put32(sector + offset + 28, size);
    memcpy(entry, sector + offset, 32);
    if (!ahci_esp_write(at, sector, 1) || !emmc_card.flush() || !ahci_esp_read(at, sector, 1) ||
        memcmp(sector + offset, entry, 32))
        return "the loader's directory entry was not written";
    for (uint32_t i = 0; i < old_count; ++i)
        if (!fat_set(old_chain[i], 0)) return "the old loader's clusters were not freed";
    free_count_add((int32_t)old_count - (int32_t)need);
    if (!emmc_card.flush()) return "the disk did not flush";
    pc_log("loader: %u bytes in %u clusters from %u; %u freed", size, need, new_chain[0],
           old_count);
    return 0;
}

const char *pc_loader_install(const void *file, uint32_t size) {
    if (!pe_valid(file, size)) return "not an x64 UEFI application";
    const char *problem = mount();
    if (problem) return problem;
    unsigned pages = (fs.cluster_sectors * SECTOR + PAGE_SIZE - 1) / PAGE_SIZE;
    if (!(cluster = vm_cpu_alloc(pages))) return "no memory for a cluster";
    problem = install(file, size);
    vm_cpu_free(cluster, pages);
    cluster = 0;
    return problem;
}
