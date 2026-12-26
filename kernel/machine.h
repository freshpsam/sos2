#ifndef SOS2_MACHINE_H
#define SOS2_MACHINE_H
#include "boot/devices.h"

/* The kernel in memory, from its linker script (arch/kernel.ld). */
extern char __image_start[], __image_end[], __text_end[], __rodata_end[], __stack_guard[];
extern char __cpu_private_start[], __cpu_private_end[];

/* The machine's description: on ARM its interrupt controller's route for the
 * scheduler's timer (arch/arm/machine.c), on x64 and x86 the local APIC's
 * (arch/x64/machine.c); and the MMIO the kernel maps. */
#if defined(__x86_64__) || defined(__i386__)
struct timer_route {
    uintptr_t lapic; /* xAPIC MMIO; 0 with x2APIC's MSRs */
    bool x2apic;
};
#else
struct timer_route {
    uintptr_t distributor, cpu;
    unsigned interrupt;
    bool qcom;
    /* GICv3's, whose CPU interface is in system registers (cpu is 0): each
     * CPU's PPIs are in its frame among the redistributors, which take
     * `redistributor_size` bytes. */
    uintptr_t redistributor;
    uint32_t redistributor_size;
};
#endif

struct machine_mapping {
    uintptr_t start;
    uint32_t size;
#if defined(__x86_64__) || defined(__i386__)
    bool write_combining; /* a framebuffer's; else uncached */
#endif
};

struct machine {
    struct timer_route timer;
    struct machine_mapping devices[MAX_VIRTIO + 32];
    unsigned device_count;
};

/* Board description only: no MMIO reads or writes. */
bool machine_init(const struct platform_devices *devices);
/* What the loader handed over: a device tree on ARM (arch/arm/fdt.c); on x64
 * and x86 the PVH start info of QEMU's loader, or a PC's boot information
 * from SOS2's UEFI loader or x86's bzImage front: memory, the initrd, the
 * command line, ACPI's CPUs and a PC's framebuffer, copied out. */
bool machine_discover(const void *boot, struct platform_devices *devices);
#if defined(__x86_64__) || defined(__i386__)
/* Where the kernel reaches a device's registers, from now on and, once
 * vm_init has mapped them, after it (arch/x64/mmu.c): on x64 identity, past
 * the boot map's 4 GiB (a PC's 64-bit PCI windows) through boot.S's tables;
 * on x86 a window in the devices' GiB, but for its top 32 MiB (the local
 * APIC and the IOAPICs), which stay identity. Uncached, or
 * write-combining for a framebuffer. 0 if it cannot. */
uintptr_t machine_early_map(uint64_t start, uint64_t size, bool write_combining);
#endif
const struct machine *machine_get(void);
/* A successful restart does not return. A failed one reports its cause. */
const char *machine_restart(void);

/* Stable identifiers used in desktop calibration records. PMIC seconds have
 * no assumed epoch. Reads never write the hardware counter. */
enum rtc_kind { RTC_UNIX = 1, RTC_PMIC = 2 };
enum rtc_kind rtc_kind(void);
bool rtc_read(uint32_t *seconds);

/* Why it cannot, or 0. */
const char *timer_init(const struct timer_route *route);
bool timer_secondary_init(void);
void timer_arm_us(uint32_t microseconds);
void timer_stop(bool acknowledge);
/* Timed idle on CPU 0, also on Krait workers with a banked timer (1 s at most). */
void cpu_sleep_us(uint32_t microseconds);
#if !defined(__x86_64__) && !defined(__i386__)
/* The interrupt that wakes a secondary CPU idle in WFI (arch/arm/smp.c's
 * cpu_rest): whether this CPU has one, sending one, and ending its own. */
bool timer_wake_ready(void);
void timer_wake(unsigned cpu);
void timer_wake_clear(void);
#endif
#endif
