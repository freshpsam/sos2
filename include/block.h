#ifndef SOS2_BLOCK_H
#define SOS2_BLOCK_H
#include "fdt.h"
/* The mounted userdata extent: a raw virtio disk or one GPT partition. Transfers use
 * an internal buffer and never expose whole-device raw writes. */
bool block_init(const struct platform_devices *devices);
uint64_t block_sectors(void);
bool block_read(uint64_t sector, void *data, unsigned sectors);
bool block_write(uint64_t sector, const void *data, unsigned sectors);
bool block_sync(void);
#endif
