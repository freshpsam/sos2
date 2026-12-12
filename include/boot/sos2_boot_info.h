#ifndef SOS2_BOOT_INFO_H
#define SOS2_BOOT_INFO_H

/* What a PC's kernel (arch/x64/machine.c) is handed in place of PVH's start
 * information: by SOS2's UEFI loader (boot/uefi/loader.c) on x64, by the
 * bzImage's front (arch/x86/linux_boot.S) on x86. It gives the memory map,
 * the resources (the system image's SORZ ramdisk, or the initrd), the sos2.*
 * command line, ACPI's root pointer (0: in the BIOS area), the GOP
 * framebuffer and the GPT GUID of the disk the system came from;
 * linux_boot.S gives no framebuffer and no disk. Both put the structure and
 * the resources below 2 GiB, which both kernels' boot maps cover (x86's maps
 * no RAM past it). */
#define SOS2_BOOT_INFO_MAGIC   0x4f464e4932534f53 /* "SOS2INFO" */
#define SOS2_BOOT_INFO_VERSION 1
#define SOS2_BOOT_MEMMAP_MAX   256
#define SOS2_BOOT_COMMAND_LINE 256
/* The structure's size and the offsets linux_boot.S fills in, which
 * machine.c checks against it. */
#define SOS2_BOOT_INFO_SIZE           6496
#define SOS2_BOOT_INFO_MODULE         24
#define SOS2_BOOT_INFO_COMMAND_LINE   88
#define SOS2_BOOT_INFO_MEMMAP_ENTRIES 344
#define SOS2_BOOT_INFO_MEMMAP         352
#define SOS2_MEMMAP_ENTRY_SIZE        24

#ifndef __ASSEMBLER__
#include <stdint.h>

/* PVH's e820 types: RAM, or kept from the kernel's use. */
enum { SOS2_MEMMAP_RAM = 1, SOS2_MEMMAP_RESERVED = 2 };

/* GOP's 32-bit blue, green, red, reserved: include/graphics.h's
 * PIXEL_XRGB8888. The loader accepts no other format. */
enum { SOS2_PIXEL_XRGB8888 = 1 };

struct sos2_memmap_entry {
    uint64_t address, size;
    uint32_t type, reserved;
};

struct sos2_boot_info {
    uint64_t magic;
    uint32_t version, size; /* size: the whole structure */
    uint64_t rsdp;
    uint64_t module, module_size;
    uint64_t framebuffer, framebuffer_size;
    uint32_t width, height, stride, format; /* stride in bytes */
    uint8_t disk_guid[16];
    char command_line[SOS2_BOOT_COMMAND_LINE];
    /* First LBA of the SATA installation partition, zero for BIOS boots. */
    uint32_t memmap_entries, install_lba;
    struct sos2_memmap_entry memmap[SOS2_BOOT_MEMMAP_MAX];
};
#endif
#endif
