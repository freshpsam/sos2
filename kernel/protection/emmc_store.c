/* The eMMC store on the devices (include/emmc_store.h). Every transfer stays
 * inside its region, through the board's driver: reads several sectors at a
 * time where it can, including whole littlefs blocks and Nexus 5 updates. A failure stops the card, and both
 * users, for the boot. */
#include "emmc_store.h"
#include "block.h"
#include "disk_partition.h"
#include "kernel_io.h"
#include "platform.h"
#include "system_store.h"

static bool ready, store_ready;
static uint64_t card_sectors;
static struct disk_partition partition, regions[SYSTEM_REGIONS];
static unsigned char bounce[4096] __attribute__((aligned(4)));

static bool read_sector(void *context, uint64_t sector, void *data) {
    (void)context;
    return emmc_card.read(sector, data);
}

/* count sectors from sector into out: in transfers of up to 256 where the
 * driver can and out is word-aligned, else one at a time. */
static bool read_sectors(uint64_t sector, unsigned char *out, unsigned count) {
    if (emmc_card.read_many && !((uintptr_t)out & 3)) {
        for (unsigned n; count; count -= n, sector += n, out += (size_t)n * 512) {
            n = count < 256 ? count : 256;
            if (!emmc_card.read_many(sector, out, n)) return false;
        }
        return true;
    }
    for (unsigned i = 0; i < count; ++i)
        if (!emmc_card.read(sector + i, out + (size_t)i * 512)) return false;
    return true;
}

bool block_init(const struct platform_devices *devices) {
    ready = false;
    partition = (struct disk_partition){0};
    if (store_ready && emmc_card.serving()) {
        partition = regions[SYSTEM_USERDATA];
        ready = partition.sectors != 0;
        return ready;
    }
    /* Otherwise a valid dedicated partition, where the board has one; a GPT
     * without it leaves the card for the installed system. */
    if (!emmc_card.dedicated_partition || !emmc_card.adopt(devices, &card_sectors) ||
        !disk_partition_find(read_sector, 0, card_sectors, &partition))
        return false;
    ready = true;
    return true;
}

uint64_t block_sectors(void) { return ready && emmc_card.serving() ? partition.sectors : 0; }

static bool valid(uint64_t sector, const void *data, unsigned count) {
    return ready && emmc_card.serving() && data && count && count <= 8 &&
           sector < partition.sectors && count <= partition.sectors - sector;
}

bool block_read(uint64_t sector, void *data, unsigned count) {
    if (!valid(sector, data, count) || !read_sectors(partition.start + sector, bounce, count))
        return false;
    memcpy(data, bounce, count * 512);
    return true;
}

/* A littlefs block (fs.c) goes in one transfer where the driver can: the
 * Nexus 5's card programs it about as fast as one sector. */
bool block_write(uint64_t sector, const void *data, unsigned count) {
    if (!valid(sector, data, count)) return false;
    memcpy(bounce, data, count * 512);
    if (emmc_card.write_many && count > 1) {
        bool done = emmc_card.write_many(partition.start + sector, bounce, count);
        kernel_io_wait();
        return done;
    }
    for (unsigned i = 0; i < count; ++i) {
        if (!emmc_card.write(partition.start + sector + i, bounce + i * 512)) return false;
        kernel_io_wait();
    }
    return true;
}

bool block_sync(void) { return ready && emmc_card.serving() && emmc_card.flush(); }

/* Only the installed medium is adopted here. The x86 BIOS/v86 kernel
 * comes from host files and uses a data-only disk. */
bool system_store_init(const struct platform_devices *devices) {
    if (store_ready && emmc_card.serving()) return true;
    if (!emmc_card.adopt(devices, &card_sectors)) return false;
    if (emmc_card.layout == EMMC_SYSTEM_PARTITION) {
        /* The driver exposes only the validated partition, relative to
         * its first sector. Even an update cannot address the shared ESP. */
        const unsigned slot = SYSTEM_BOOT_LIMIT / 512;
        if (card_sectors < 2 * slot + 4096) return false;
        regions[SYSTEM_BOOT] = (struct disk_partition){0, slot};
        regions[SYSTEM_CACHE] = (struct disk_partition){slot, slot};
        regions[SYSTEM_USERDATA] = (struct disk_partition){2 * slot, card_sectors - 2 * slot};
        store_ready = true;
        return true;
    }
    struct disk_partition data = {0};
    if (emmc_card.layout == EMMC_DATA_DISK) {
        if (!disk_partition_find(read_sector, 0, card_sectors, &data)) return false;
    } else {
        if (disk_partition_named(read_sector, 0, card_sectors, "userdata", &data)) {
            if (data.start % 8 || data.sectors < 4096) data.sectors = 0;
            data.sectors &= ~(uint64_t)7;
        }
        struct disk_partition boot, cache;
        unsigned kept = emmc_card.loader_sectors;
        if (!disk_partition_named(read_sector, 0, card_sectors, "boot", &boot) ||
            !disk_partition_named(read_sector, 0, card_sectors, "cache", &cache) ||
            boot.sectors < kept + SYSTEM_BOOT_LIMIT / 512 || cache.sectors < SYSTEM_BOOT_LIMIT / 512)
            return false;
        regions[SYSTEM_BOOT] = (struct disk_partition){boot.start + kept, boot.sectors - kept};
        regions[SYSTEM_CACHE] = cache;
    }
    regions[SYSTEM_USERDATA] = data;
    store_ready = true;
    return true;
}

uint64_t system_store_sectors(enum system_region region) {
    return store_ready && emmc_card.serving() && (unsigned)region < SYSTEM_REGIONS
               ? regions[region].sectors
               : 0;
}

static bool in_region(enum system_region region, uint64_t sector, const void *data,
                      unsigned count) {
    return store_ready && emmc_card.serving() && (unsigned)region < SYSTEM_REGIONS && data &&
           count && sector < regions[region].sectors && count <= regions[region].sectors - sector;
}

bool system_store_read(enum system_region region, uint64_t sector, void *data, unsigned count) {
    return in_region(region, sector, data, count) &&
           read_sectors(regions[region].start + sector, data, count);
}

bool system_store_write(enum system_region region, uint64_t sector, const void *data,
                        unsigned count) {
    if (!in_region(region, sector, data, count)) return false;
    if (emmc_card.write_many && count > 1 && count <= sizeof(bounce) / 512) {
        memcpy(bounce, data, count * 512);
        return emmc_card.write_many(regions[region].start + sector, bounce, count);
    }
    const unsigned char *in = data;
    for (unsigned i = 0; i < count; ++i) {
        memcpy(bounce, in + (size_t)i * 512, 512);
        if (!emmc_card.write(regions[region].start + sector + i, bounce)) return false;
    }
    return true;
}

bool system_store_sync(void) { return store_ready && emmc_card.serving() && emmc_card.flush(); }

bool emmc_store_find(const struct platform_devices *devices, const char *name,
                     struct disk_partition *out) {
    return emmc_card.adopt(devices, &card_sectors) &&
           disk_partition_named(read_sector, 0, card_sectors, name, out);
}

bool emmc_store_read(const struct disk_partition *in, uint64_t sector, void *data, unsigned count) {
    return emmc_card.serving() && data && count && sector < in->sectors &&
           count <= in->sectors - sector && read_sectors(in->start + sector, data, count);
}
