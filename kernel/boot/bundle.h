#ifndef SOS2_BOOT_BUNDLE_H
#define SOS2_BOOT_BUNDLE_H
#include "devices.h"
#include "wire.h"

/* SORZ v3: a 128-byte header (magic, version, header size, stream size,
 * expanded size, stream CRC-32, expanded CRC-32, LZMA properties byte, then
 * 8 branch filters, each a filter, its start and its size in the expanded
 * data: in order and apart, unused ones zero and last) and one raw LZMA
 * stream with an end marker (third_party/lzma). The branch filters made the
 * branch targets of the shared code (the engine's and the GL library's)
 * absolute before compression: xz's ARM64 one AArch64 code's BL and ADRP,
 * the ARM and Thumb-2 ones ARM32 code's B, BL and BLX (B.W in Thumb-2).
 * Decoding makes them relative again, before the expanded CRC-32 is
 * checked. */
enum {
    BOOT_BUNDLE_MAGIC = 0x5a524f53 /* "SORZ" */,
    BOOT_BUNDLE_VERSION = 3,
    BOOT_BUNDLE_HEADER = 128,
    BOOT_BUNDLE_FILTERS = 8,
    BOOT_BUNDLE_FILTER_NONE = 0,
    BOOT_BUNDLE_FILTER_ARM64 = 1,
    BOOT_BUNDLE_FILTER_ARM = 2,
    BOOT_BUNDLE_FILTER_THUMB = 3,
    BOOT_BUNDLE_LIMIT = 256u * 1024 * 1024
};

/* Whether p begins a SORZ ramdisk of `size` bytes. */
static inline bool boot_bundle_header(const void *p, uint64_t size) {
    const unsigned char *h = p;
    return size > BOOT_BUNDLE_HEADER && le32(h) == BOOT_BUNDLE_MAGIC &&
           le32(h + 4) == BOOT_BUNDLE_VERSION && le32(h + 8) == BOOT_BUNDLE_HEADER &&
           le32(h + 12) == size - BOOT_BUNDLE_HEADER;
}

/* Expand the SORZ ramdisk, which boot_memory_available has passed, and
 * replace its handoff with the validated output's range. */
bool boot_bundle_prepare(struct platform_devices *);
#endif
