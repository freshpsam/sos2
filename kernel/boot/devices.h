#ifndef SOS2_BOOT_DEVICES_H
#define SOS2_BOOT_DEVICES_H
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "graphics/pixels.h"
#include "arch/smp.h"
#define MAX_VIRTIO           32
#define MAX_RAM_REGIONS      16
#define MAX_RESERVED_REGIONS 64
#define MAX_BOOT_CPUS        ARCH_CPU_MAX

enum cpu_boot_method { CPU_BOOT_NONE, CPU_BOOT_SMC, CPU_BOOT_HVC };

struct memory_region {
    uint64_t start, size;
};

/* What the kernel starts with, as its loader's device tree or tables say
 * (machine_discover in kernel/machine.h). */
struct platform_devices {
    uintptr_t virtio[MAX_VIRTIO];
    size_t virtio_count;
    /* The kernel's static memory, the device tree (none on x64 and x86) and
     * the ramdisk; a size of 0 without one. */
    struct memory_region kernel, dtb, initrd;
    char bootargs[256]; /* the sos2.* arguments alone (kernel/boot/arguments.h) */
    bool board_tree;    /* the device tree is SOS2_BOARD_COMPATIBLE's (kernel/boot/layout.h) */
    struct memory_region ram_regions[MAX_RAM_REGIONS];
    size_t ram_region_count;
    struct memory_region reserved_regions[MAX_RESERVED_REGIONS];
    size_t reserved_region_count;
    struct framebuffer framebuffer;
    uint64_t framebuffer_size; /* 0 without one */
    uint32_t cpu_mpidr[MAX_BOOT_CPUS];
    unsigned cpu_count;
    enum cpu_boot_method psci_method;
    uint32_t psci_cpu_on;
    /* A gpio-keys power key (Linux KEY_POWER), such as QEMU virt's power
     * button: its PL061 GPIO controller, 0 without one, and its pin. */
    uintptr_t power_key_gpio;
    uint32_t power_key_pin;
#ifdef SOS2_BOARD_GTA7LITE
    /* The Galaxy Tab A7 Lite: its MT8768's arm,gic-v3 interrupt controller. */
    bool gicv3;
    /* MediaTek LK's framebuffer handoff (/chosen atag,videolfb): its base and
     * size, 0 without one, and the panel driver LK found. */
    uint64_t videolfb_base;
    uint32_t videolfb_vram;
    char lcm_name[64];
    /* MediaTek's boot-params buffer in SRAM (/chosen ram_console), which keeps
     * the reboot reason across a restart (boards/gta7lite/board.c): taken only
     * as a small SRAM buffer, else 0. */
    uint32_t ram_console_start, ram_console_size;
#endif
#if defined(__x86_64__) || defined(__i386__)
    /* A PC: the GPT GUID of the disk SOS2's UEFI loader started it from
     * (boards/pc/boot_info.h), where its system and data are. */
    uint8_t boot_disk_guid[16];
    uint32_t install_lba;
    bool has_boot_disk;
    /* PCI Express configuration space (ACPI's MCFG) for segment 0: buses
     * ecam_first_bus to ecam_last_bus, 1 MiB each from ecam. */
    uint64_t ecam;
    uint8_t ecam_first_bus, ecam_last_bus;
    /* The MMIO a PC's drivers use (boards/pc/pci.c), at the addresses the
     * kernel reaches it by (machine_early_map), which it maps uncached
     * beside its own devices (arch/x64/machine.c). */
    struct memory_region mmio[24];
    size_t mmio_count;
    /* ACPI's fixed hardware (the FADT): the PM1 event and control blocks
     * (I/O ports), whether the power button is a fixed one, and the SMI
     * command that turns ACPI mode on. */
    uint16_t pm1a_event, pm1b_event, pm1a_control;
    uint8_t pm1_event_length, acpi_enable;
    uint16_t smi_command;
    bool fixed_power_button;
#endif
};

static inline bool regions_overlap(struct memory_region a, struct memory_region b) {
    return a.start < b.start + b.size && b.start < a.start + a.size;
}
#endif
