#ifndef SOS2_STORAGE_H
#define SOS2_STORAGE_H
#include "boot/devices.h"

/* The disk's users (storage.c): the data volume and the installed system's
 * boot image and update staging, each inside a region of its own. They are
 * separate GPT partitions on Android devices and parts of one partition on
 * x64. lk2nd keeps the first 512 KiB of the Redmi 2's boot partition. The
 * x86 data disk and QEMU's have only user data. */
enum system_region { SYSTEM_BOOT, SYSTEM_CACHE, SYSTEM_USERDATA, SYSTEM_REGIONS };

#ifndef SOS2_DEVICE
/* QEMU uses a raw data volume and has no installed system region. */
enum { SYSTEM_BOOT_LIMIT = 32 * 1024 * 1024 - 512 * 1024 };
#endif

/* The installed system's regions, or the data volume of a system started
 * from elsewhere. */
bool storage_init(const struct platform_devices *, bool installed);
/* 0 without the region, or once a failure has stopped the disk for the boot. */
uint64_t storage_sectors(enum system_region);
bool storage_read(enum system_region, uint64_t sector, void *data, unsigned count);
bool storage_write(enum system_region, uint64_t sector, const void *data, unsigned count);
/* Flush the disk's cache, so what was written survives a power loss. */
bool storage_sync(void);

enum disk_layout { DISK_RAW, DISK_ANDROID, DISK_DATA_PARTITION, DISK_SYSTEM_PARTITION };

/* A board's disk, which moves 512-byte sectors of the eMMC's user area, a
 * SATA disk's SOS2 partition or QEMU's disk image. Each board links one. */
extern const struct disk_driver {
    enum disk_layout layout;
    /* Takes over the disk as the loader left it, once per boot: true while
     * it serves, with its size in sectors. */
    bool (*adopt)(const struct platform_devices *, uint64_t *sectors);
    /* False once a failure has stopped the disk for the boot. */
    bool (*serving)(void);
    /* Reads or writes count sectors, at most at_once of them (8 for a write),
     * any buffer: a write returns with their programming finished. */
    bool (*transfer)(bool writing, uint64_t sector, void *data, unsigned count);
    /* The disk's cache written back. */
    bool (*flush)(void);
    unsigned at_once;
    /* The boot partition's first sectors, which the loader keeps. */
    unsigned loader_sectors;
    /* Without an installed system, the data volume is a dedicated GPT
     * partition (the Redmi 2's; disk_partition.h). */
    bool dedicated_partition;
} disk_driver;
#endif
