#ifndef SOS2_ARM_H
#define SOS2_ARM_H
#include "machine.h"
#include "arch/cpu.h"

/* The linked ARM board: its interrupt controller, its MMIO (the interrupt
 * controller's too) with what the device tree or the loader adds to it, and
 * its clock. A board with its own restart operation overrides the firmware's
 * PSCI reset. */
struct arm_board {
    struct timer_route timer;
    const struct machine_mapping *devices;
    unsigned device_count;
    bool (*map_more)(const struct platform_devices *);
    enum rtc_kind clock_kind;
    bool (*read_clock)(uint32_t *);
    const char *(*restart)(void);
};
extern const struct arm_board arm_board;

/* Fills devices from a flattened device tree (fdt.c). */
bool fdt_discover(const void *blob, struct platform_devices *devices);
/* The same address, user-window and table-capacity checks for every mapping. */
bool arm_map_device(uintptr_t start, uint32_t size);

/* Whole-cache maintenance is restricted to boot, before releasing other CPUs. */
void arm_dcache_invalidate_all(void);
void arm_dcache_invalidate_local(void);
#ifndef __aarch64__
/* The Redmi 2's CPU power-down. */
void arm_dcache_clean_invalidate_local(void);
void arm_dcache_clean_invalidate_all(void);
/* The lines of a range, cleaned to the point of coherency and invalidated:
 * what the CPU wrote through a cached alias, for a device to read
 * (arch/arm32/mmu.c). */
void arm_dcache_clean_invalidate_range(uintptr_t address, size_t bytes);
#endif
void arm_cache_restore(uint32_t control);
uint32_t arm_cache_control(void);
#ifndef __aarch64__
/* Memory types under TEX remap (SCTLR.TRE), as Linux's ARMv7 setup: a
 * descriptor's TEX[0], C and B pick type n as they do without remap (0
 * Strongly-ordered, 1 Device, 2 write-through, 3 write-back, 4-6
 * non-cacheable, 7 write-back write-allocate), and shareable (S=1) Normal
 * memory is Inner Shareable. Without remap S=1 means Outer Shareable, which
 * Krait (the Nexus 5) keeps out of its L1 data cache. PRRR and NMRR are per
 * CPU; set them before translation. */
#define ARM_PRRR      0xff0aaaa4u
#define ARM_NMRR      0x40e040e0u
#define ARM_SCTLR_TRE (1u << 28)

static inline void arm_memory_types(void) {
    __asm__ volatile("mcr p15, 0, %0, c10, c2, 0\n mcr p15, 0, %1, c10, c2, 1\n isb"
                     :
                     : "r"(ARM_PRRR), "r"(ARM_NMRR)
                     : "memory");
}

/* SCTLR with translation, TEX remap, XP, WXN (no page is writable and
 * executable; a CPU drops it in a space with a JIT window, arch/arm32/mmu.c),
 * the instruction cache and branch prediction on, the access flag off, and
 * the data cache as asked. */
static inline uint32_t arm_translated(uint32_t control, bool data_cache) {
    return (control & ~(1u << 29)) | ARM_SCTLR_TRE | (1u << 23) | (1u << 19) | (1u << 12) |
           (1u << 11) | 1 | (data_cache ? 4 : 0);
}
#endif

/* Validate all ranges first. The decoder reads the ramdisk, the trial
 * loader replaces it only after verifying the full candidate in the arena.
 * Both use CPU accesses exclusively while these mappings are active. */
enum arm_boot_use { ARM_BOOT_DECODE, ARM_BOOT_TRIAL };
bool arm_boot_cache_begin(const struct platform_devices *, uintptr_t ramdisk, size_t ramdisk_size,
                          uintptr_t arena, size_t arena_size, enum arm_boot_use);
void arm_boot_cache_end(void);
/* The tables behind it (arch/<arch>/boot_cache.c): all Device memory and
 * execute-never, or the kernel mapped too; a range's pages, with the
 * attributes of arch/mmu.h; and translation on with them. */
void boot_tables_init(void);
bool boot_tables_kernel(void);
bool boot_tables_map(uintptr_t address, size_t size, pte_t flags);
void boot_tables_install(uint32_t control, bool data_cache);
#ifdef SOS2_BOARD_NEXUS5
/* From the Nexus 5's entry (boot.S), after BSS is cleared: translation, the
 * instruction cache and branch prediction on behind tables of the kernel
 * alone (arch/arm32/boot_cache.c); the data cache stays off. early: whether
 * those tables are in use, until vm_init installs the kernel's. */
void arm_early_mmu(void);
bool arm_boot_cache_early(void);
#else
static inline bool arm_boot_cache_early(void) { return false; }
#endif
#endif
