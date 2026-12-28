#include "image.h"
#include "elf.h"
#include "boot/bundle.h"
#include "platform.h"
#include "system/sha256.h"
#include "system/update.h"

/* An ELF or program header, which can cross into the next sector. */
static bool read_pc_elf(const void *source, uint64_t offset, void *out, size_t bytes) {
    const struct pc_image_header *image = source;
    uint32_t at = (uint32_t)(image->kernel_offset + offset);
    const unsigned char *piece = update_image_piece(at - at % 512, 2);
    if (piece) memcpy(out, piece + at % 512, bytes);
    return piece != 0;
}

/* The kernel or the resources, from a 4 KiB boundary on. */
static bool pc_part_valid(uint32_t offset, uint32_t size, uint32_t expected) {
    uint32_t crc = 0;
    while (size) {
        uint32_t n = size < 4096 ? size : 4096;
        const unsigned char *piece = update_image_piece(offset, (n + 511) / 512);
        if (!piece) return false;
        crc = crc32_ieee_update(crc, piece, n);
        offset += n;
        size -= n;
    }
    return crc == expected;
}

/* tools/package/x64.py's system image (boards/pc/image.h), as SOS2's
 * UEFI loader starts it: its header whole, the kernel's ELF, as this
 * kernel's, and the compressed resources, a SORZ header of their size, in
 * order at 4 KiB boundaries and ending the image, with the installed SATA
 * command line. */
bool update_image_valid(uint32_t size) {
    static union {
        struct pc_image_header h;
        unsigned char bytes[PC_IMAGE_HEADER];
    } header;
    const struct pc_image_header *h = &header.h;
    struct pc_elf_layout layout;
    const unsigned char *piece = update_image_piece(0, sizeof(header) / 512);
    if (!piece) return false;
    memcpy(&header, piece, sizeof(header));
    if (pc_image_check(&header.h, crc32_ieee) || h->image_size != size ||
        pc_elf_check(h, h->kernel_size, read_pc_elf, &layout))
        return false;
    piece = update_image_piece((uint32_t)h->ramdisk_offset, 1);
    return piece && boot_bundle_header(piece, h->ramdisk_size) &&
           pc_part_valid((uint32_t)h->kernel_offset, (uint32_t)h->kernel_size, h->kernel_crc) &&
           pc_part_valid((uint32_t)h->ramdisk_offset, (uint32_t)h->ramdisk_size, h->ramdisk_crc);
}
