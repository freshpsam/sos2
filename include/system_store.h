#ifndef SOS2_SYSTEM_STORE_H
#define SOS2_SYSTEM_STORE_H
#include "fdt.h"

/* Installed devices keep the bootable system, disposable update staging,
 * and persistent apps and data in separate GPT partitions. lk2nd keeps
 * the first 512 KiB of the Redmi 2 boot partition. The x64 USB stick also
 * has an EFI partition. The x86 data disk has only sos2-data. */
enum system_region { SYSTEM_BOOT, SYSTEM_CACHE, SYSTEM_USERDATA, SYSTEM_REGIONS };

enum {
    SYSTEM_UPDATE_HEADER = 4096,
    SYSTEM_RELEASE_MAX = 47
};

/* The first 4 KiB of a device's update (sos2-redmi2.update and the
 * others); the rest is zero. The boot image follows at 4 KiB and ends the
 * file. */
struct system_update_header {
    char magic[8];                   /* "SOS2UPDT" */
    uint32_t version, header_size;   /* 2, 4096 */
    char board[16];                  /* redmi2-wt88047, gta7litewifi, lge-hammerhead, x64 or x86 */
    char release[48];                /* 1-47 printable ASCII characters */
    uint32_t boot_offset, boot_size; /* 4096 and a whole number of 2 KiB pages */
    uint8_t boot_sha256[32];
    uint32_t total_size; /* the file's */
    uint32_t crc32;      /* of the 124 bytes above */
};

_Static_assert(sizeof(struct system_update_header) == 128, "update header layout");

/* Bounded access to the regions discovered on the boot device. */
bool system_store_init(const struct platform_devices *);
uint64_t system_store_sectors(enum system_region);
bool system_store_read(enum system_region, uint64_t sector, void *data, unsigned count);
bool system_store_write(enum system_region, uint64_t sector, const void *data, unsigned count);
/* Flush the card's cache, so what was written survives a power loss. */
bool system_store_sync(void);
#endif
