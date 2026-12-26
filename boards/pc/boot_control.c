#include "pc.h"
#include "image.h"
#include "platform.h"
#include "system/sha256.h"
#include "storage/storage.h"

/* The boot control block at the end of the installed system's staging slot
 * (boards/pc/image.h), which the loader reads before each start. */
static uint32_t block[128];

bool pc_control_read(struct pc_boot_control *c) {
    if (storage_sectors(SYSTEM_CACHE) &&
        storage_read(SYSTEM_CACHE, PC_CONTROL_OFFSET / 512, block, 1)) {
        memcpy(c, block, sizeof(*c));
        if (pc_control_valid(c, crc32_ieee)) return true;
    }
    *c = (struct pc_boot_control){0};
    return false;
}

bool pc_control_write(struct pc_boot_control *c) {
    pc_control_seal(c, crc32_ieee);
    memset(block, 0, sizeof(block));
    memcpy(block, c, sizeof(*c));
    return storage_sectors(SYSTEM_CACHE) &&
           storage_write(SYSTEM_CACHE, PC_CONTROL_OFFSET / 512, block, 1) && storage_sync();
}
