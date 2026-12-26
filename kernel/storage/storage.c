#include "storage.h"
#include "disk_partition.h"
#include "process/kernel_io.h"
#include "platform.h"

/* Every transfer stays inside its region, through the board's driver. A
 * failure stops the disk, and all of its users, for the boot. */
static uint64_t disk_sectors;
static struct disk_partition regions[SYSTEM_REGIONS]; /* without sectors: absent */
static bool ready;

static bool move(enum system_region region, bool writing, uint64_t sector, void *data,
                 unsigned count) {
    const struct disk_partition *in = &regions[region];
    if (!disk_driver.serving() || !data || !count || sector >= in->sectors ||
        count > in->sectors - sector)
        return false;
    /* No disk was tried with writes of more than a littlefs block. */
    const unsigned most = writing && disk_driver.at_once > 8 ? 8 : disk_driver.at_once;
    for (unsigned char *at = data; count;) {
        unsigned n = count < most ? count : most;
        if (!disk_driver.transfer(writing, in->start + sector, at, n)) return false;
        /* An update lets the desktop run by its own clock (system/update.c). */
        if (writing && region == SYSTEM_USERDATA) kernel_io_wait();
        at += n * 512;
        sector += n;
        count -= n;
    }
    return true;
}

static bool read_sector(void *, uint64_t sector, void *data) {
    return disk_driver.transfer(false, sector, data, 1);
}

static bool find(const char *name, struct disk_partition *out) {
    return disk_partition_named(read_sector, 0, disk_sectors, name, out);
}

/* Only the installed medium is adopted for an installed system: QEMU and the
 * x86 BIOS load theirs from host files. */
bool storage_init(const struct platform_devices *devices, bool installed) {
    if (ready && disk_driver.serving()) return true;
    enum disk_layout layout = disk_driver.layout;
    struct disk_partition boot = {0}, cache = {0}, data = {0};
    if (installed ? layout == DISK_RAW : layout != DISK_RAW && !disk_driver.dedicated_partition)
        return false;
    if (!disk_driver.adopt(devices, &disk_sectors)) return false;
    if (layout == DISK_RAW) data.sectors = disk_sectors;
    else if (!installed || layout == DISK_DATA_PARTITION) {
        if (!disk_partition_find(read_sector, 0, disk_sectors, &data)) return false;
    } else if (layout == DISK_SYSTEM_PARTITION) {
        /* The driver exposes only the validated partition, relative to
         * its first sector. Even an update cannot address the shared ESP. */
        const unsigned slot = SYSTEM_BOOT_LIMIT / 512;
        if (disk_sectors < 2 * slot + 4096) return false;
        boot = (struct disk_partition){0, slot};
        cache = (struct disk_partition){slot, slot};
        data = (struct disk_partition){2 * slot, disk_sectors - 2 * slot};
    } else {
        const unsigned kept = disk_driver.loader_sectors, limit = SYSTEM_BOOT_LIMIT / 512;
        if (find("userdata", &data))
            data.sectors = data.start % 8 || data.sectors < 4096 ? 0 : data.sectors & ~(uint64_t)7;
        if (!find("boot", &boot) || !find("cache", &cache) || boot.sectors < kept + limit ||
            cache.sectors < limit)
            return false;
        boot.start += kept;
        boot.sectors -= kept;
    }
    regions[SYSTEM_BOOT] = boot;
    regions[SYSTEM_CACHE] = cache;
    regions[SYSTEM_USERDATA] = data;
    ready = true;
    return true;
}

uint64_t storage_sectors(enum system_region region) {
    return disk_driver.serving() ? regions[region].sectors : 0;
}

bool storage_read(enum system_region region, uint64_t sector, void *data, unsigned count) {
    return move(region, false, sector, data, count);
}

bool storage_write(enum system_region region, uint64_t sector, const void *data, unsigned count) {
    return move(region, true, sector, (void *)(uintptr_t)data, count);
}

bool storage_sync(void) { return ready && disk_driver.serving() && disk_driver.flush(); }
