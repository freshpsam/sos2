#ifndef SOS2_PC_IMAGE_H
#define SOS2_PC_IMAGE_H
#include <stdint.h>

/* A PC's system image, at the start of the sos2 partition and, after the
 * update header, in an update (include/system_store.h): this 4 KiB header,
 * the kernel's ELF and the resources (a SORZ ramdisk), each at a 4 KiB
 * boundary. tools/package_pc.py writes it, SOS2's UEFI loader starts it
 * (boot/uefi/loader.c) and the kernel checks an update's before writing it
 * (kernel/protection/system_update.c). An update clears the partition's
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
#endif
