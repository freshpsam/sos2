#include "pc.h"
#include "pc_image.h"
#include "platform.h"
#include "sha256.h"
#include "system_store.h"

/* The boot control block at the end of the installed system's staging slot
 * (include/boot/pc_image.h), which the loader reads before each start. */
static uint32_t block[128];

static bool crc32(const void *data, uint32_t size, uint32_t *crc) {
    *crc = crc32_ieee(data, size);
    return true;
}

bool pc_control_read(struct pc_boot_control *c) {
    if (system_store_sectors(SYSTEM_CACHE) &&
        system_store_read(SYSTEM_CACHE, PC_CONTROL_OFFSET / 512, block, 1)) {
        memcpy(c, block, sizeof(*c));
        if (pc_control_valid(c, crc32)) return true;
    }
    *c = (struct pc_boot_control){0};
    return false;
}

bool pc_control_write(struct pc_boot_control *c) {
    pc_control_seal(c, crc32);
    memset(block, 0, sizeof(block));
    memcpy(block, c, sizeof(*c));
    return system_store_sectors(SYSTEM_CACHE) &&
           system_store_write(SYSTEM_CACHE, PC_CONTROL_OFFSET / 512, block, 1) &&
           system_store_sync();
}
