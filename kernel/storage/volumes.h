#ifndef SOS2_VOLUMES_H
#define SOS2_VOLUMES_H
#include "boot/devices.h"
#include "lfs.h"

/* The two volumes that processes' files are on (fs.c). The data volume is
 * littlefs on disk or, in a temporary session, RAM. The temporary volume is
 * always RAM (ramfs.h). Both use absolute internal paths. volumes.c mounts
 * them and keeps the kernel's settings; of fs.h it has fs_persistent_ready,
 * fs_session_only, fs_userdata and fs_settings_*. */
enum { DATA, TEMP, VOLUMES };

enum {
    BLOCK = 4096,
    /* littlefs's caches, a block each: it programs a file's data as its cache
     * fills, so writes reach the eMMC a block at a time, in one transfer where
     * the driver can (storage.h), and it reads metadata a block at a time.
     * With 512 bytes the Nexus 5 moved a sector per command. */
    CACHE = 4096
};

extern struct volume {
    lfs_t fs;
    struct lfs_config config;
    unsigned char *memory;
    bool mounted;
    unsigned blocks; /* physical capacity, including during a size-discovering mount */
} volumes[VOLUMES];

static inline bool in_ram(const struct volume *v) { return v == &volumes[TEMP]; }

void volumes_init(const struct platform_devices *devices);
#endif
