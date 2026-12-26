#ifndef SOS2_PC_IMAGE_H
#define SOS2_PC_IMAGE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A PC's system image, at the start of the sos2 partition and, after the
 * update header, in an update (sdk/include/user_abi.h): this 4 KiB header,
 * the kernel's ELF and the resources (a SORZ ramdisk), each at a 4 KiB
 * boundary. tools/package/x64.py writes it, SOS2's UEFI loader starts it
 * (boards/pc/loader/loader.c) and the kernel checks an update's before writing
 * it (boards/pc/image.c). An update clears the partition's
 * first sector first and writes it last, so an interrupted one leaves no
 * magic for the loader to start. CRC-32s are zlib's. */
#define PC_IMAGE_MAGIC        "SOS2PCIM"
#define PC_IMAGE_VERSION      1
#define PC_IMAGE_HEADER       4096
#define PC_IMAGE_COMMAND_LINE 256

/* On a shared SATA disk, one GPT partition named "sos2", type
 * f0053ec7-4631-456a-a2cb-633853e1276e. Two fixed slots (boot and
 * update staging) followed by the data volume, at least 2 MiB. */
#define PC_INSTALL_NAME "sos2"
#define PC_INSTALL_COMMAND "sos2.storage=installed"
#define PC_INSTALL_GUID_BYTES \
    {0xc7, 0x3e, 0x05, 0xf0, 0x31, 0x46, 0x6a, 0x45, 0xa2, 0xcb, 0x63, 0x38, 0x53, 0xe1, 0x27, 0x6e}
#define PC_SLOT_SECTORS (64u * 2048)
#define PC_INSTALL_MIN  (2 * PC_SLOT_SECTORS + 4096)

/* An image fills at most PC_IMAGE_MAX of a slot. The update staging slot's
 * last 2 MiB holds the boot control block, then two 512 KiB boot logs
 * (offsets within that slot). The control block asks the loader to start
 * the staged image once (a trial), with `sos2.trial=MINUTES,HEADERCRC`
 * added to its command line; the loader clears it before starting that
 * image, so the next start is the installed system's. The kernel names the
 * log its boot writes, the other keeping the boot before. */
#define PC_IMAGE_MAX          (62u << 20)
#define PC_CONTROL_OFFSET     PC_IMAGE_MAX
#define PC_LOG_OFFSET         (63u << 20)
#define PC_LOG_BYTES          (512u << 10)
#define PC_CONTROL_MAGIC      "SOS2BOOT"
#define PC_CONTROL_VERSION    1
#define PC_TRIAL_MINUTES_MAX  1440

struct pc_boot_control {
    char magic[8];
    uint32_t version;
    uint32_t trial;            /* 1: start the staged image once */
    uint32_t trial_header_crc; /* that image's header_crc */
    uint32_t trial_minutes;    /* then restart, unless kept */
    uint32_t log;              /* the log area the latest boot writes: 0 or 1 */
    uint32_t crc;              /* of the bytes above with this field zero */
};

/* The caller's CRC-32: crc32_ieee (kernel/system/sha256.h), or the firmware's. */
typedef uint32_t (*pc_crc32)(const void *data, size_t size);

/* A control block's magic, version and CRC checked. */
static inline bool pc_control_valid(struct pc_boot_control *c, pc_crc32 crc32) {
    uint32_t expected = c->crc;
    c->crc = 0;
    bool valid = !__builtin_memcmp(c->magic, PC_CONTROL_MAGIC, 8) &&
                 c->version == PC_CONTROL_VERSION && crc32(c, sizeof(*c)) == expected;
    c->crc = expected;
    return valid;
}

/* Its magic, version and CRC filled in, for writing. */
static inline void pc_control_seal(struct pc_boot_control *c, pc_crc32 crc32) {
    __builtin_memcpy(c->magic, PC_CONTROL_MAGIC, 8);
    c->version = PC_CONTROL_VERSION;
    c->crc = 0;
    c->crc = crc32(c, sizeof(*c));
}

struct pc_image_header {
    char magic[8];
    uint32_t version, header_size;
    uint64_t kernel_offset, kernel_size;
    uint64_t ramdisk_offset, ramdisk_size;
    uint64_t image_size;
    uint32_t kernel_crc, ramdisk_crc;
    char command_line[PC_IMAGE_COMMAND_LINE];
    uint32_t header_crc; /* of the whole 4 KiB header with this field zero */
};

/* Why the 4 KiB at h are no image's header, or NULL: its CRC-32, the installed
 * system's command line, then the kernel and the resources in order, each at
 * the next 4 KiB boundary, ending the image. */
static inline const char *pc_image_check(struct pc_image_header *h, pc_crc32 crc32) {
    if (__builtin_memcmp(h->magic, PC_IMAGE_MAGIC, 8))
        return "no system image in the slot (possibly an interrupted update)";
    uint32_t expected = h->header_crc;
    h->header_crc = 0;
    bool intact = h->version == PC_IMAGE_VERSION && h->header_size == PC_IMAGE_HEADER &&
                  crc32(h, PC_IMAGE_HEADER) == expected;
    h->header_crc = expected;
    if (!intact) return "the system image's header is damaged";
    uint64_t ramdisk = (h->kernel_offset + h->kernel_size + 4095) & ~(uint64_t)4095;
    if (h->kernel_offset != PC_IMAGE_HEADER || h->kernel_size < 64 ||
        h->kernel_size > PC_IMAGE_MAX || h->ramdisk_offset != ramdisk || !h->ramdisk_size ||
        h->ramdisk_size > PC_IMAGE_MAX || h->image_size > PC_IMAGE_MAX ||
        h->image_size != ((ramdisk + h->ramdisk_size + 4095) & ~(uint64_t)4095) ||
        __builtin_memcmp(h->command_line, PC_INSTALL_COMMAND, sizeof(PC_INSTALL_COMMAND)))
        return "the system image's layout is invalid";
    return 0;
}
#endif
