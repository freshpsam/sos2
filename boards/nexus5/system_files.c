#include "nexus5.h"
#include "emmc_store.h"
#include "ext4.h"

/* Android's system partition, which SOS2 reads and never writes: the audio
 * DSP's firmware (adsp.c), and Wi-Fi's when the image carries none
 * (bcm4339.c). Mounted on first use, from the service worker. */
static struct disk_partition partition;
static struct ext4_volume volume;
static bool mounted;

static bool read_system(void *context, uint64_t sector, void *data, unsigned count) {
    (void)context;
    return emmc_store_read(&partition, sector, data, count);
}

const char *nexus5_system_mount(void) {
    if (mounted) return 0;
    if (!emmc_store_find(nexus5_devices(), "system", &partition)) return "no system partition";
    if (!ext4_mount(&volume, read_system, 0, partition.sectors))
        return "the system partition is not ext4";
    mounted = true;
    return 0;
}

bool nexus5_system_open(const char *path, struct ext4_file *file) {
    return mounted && ext4_open(&volume, path, file);
}

bool nexus5_system_read(const struct ext4_file *file, uint64_t offset, void *data, size_t count) {
    return mounted && ext4_read(&volume, file, offset, data, count);
}
