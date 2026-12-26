#include "arm.h"
#include "arch/mmu.h"
#include "platform.h"

/* Trial loading and SORZ decoding run before vm_init, while translation is
 * off and every data access is uncached Device memory. Temporary identity
 * tables (arch/arm32/boot_cache.c, arch/arm64/boot_cache.c) cache what the
 * loader and decoder touch; vm_init then builds the real ones. The rest of
 * the low 4 GiB stays Device memory for early MMIO, and the inherited scanout
 * is Normal non-cacheable. Only the boot CPU runs, and no device writes
 * cached RAM meanwhile. */
static uint32_t saved_control;
static bool enabled;

/* Everything Device memory and execute-never, then the kernel: its text
 * executable, its read-only data and the rest (data, BSS, stacks) not. */
bool boot_tables_kernel(void) {
    boot_tables_init();
    return boot_tables_map((uintptr_t)__image_start, (size_t)(__text_end - __image_start),
                           CACHED | KERNEL_RO) &&
           boot_tables_map((uintptr_t)__text_end, (size_t)(__rodata_end - __text_end),
                           CACHED | KERNEL_RO | XN) &&
           boot_tables_map((uintptr_t)__rodata_end, (size_t)(__image_end - __rodata_end),
                           CACHED | KERNEL_RW | XN);
}

bool arm_boot_cache_begin(const struct platform_devices *d, uintptr_t ramdisk, size_t ramdisk_size,
                          uintptr_t arena, size_t arena_size, enum arm_boot_use use) {
    /* Translation already on only behind the Nexus 5's early tables, which
     * stay in use: the kernel's own entries are kept, these ranges added. */
    uint32_t control = arm_cache_control();
    bool early = arm_boot_cache_early();
    if (enabled || (control & 4) || ((control & 1) && !early)) return false;
    if ((!early && !boot_tables_kernel()) ||
        !boot_tables_map(d->dtb.start, d->dtb.size, CACHED | KERNEL_RO | XN) ||
        !boot_tables_map(ramdisk, ramdisk_size,
                         CACHED | (use == ARM_BOOT_TRIAL ? KERNEL_RW : KERNEL_RO) | XN) ||
        !boot_tables_map(arena, arena_size, CACHED | KERNEL_RW | XN) ||
        (d->framebuffer_size && !boot_tables_map((uintptr_t)d->framebuffer.pixels,
                                                 d->framebuffer_size, NORMAL | KERNEL_RW | XN)))
        return false;
    saved_control = control;
    arm_dcache_invalidate_all();
    boot_tables_install(control, true);
    enabled = true;
    return true;
}

void arm_boot_cache_end(void) {
    if (!enabled) panic("boot cache not active");
    enabled = false;
    arm_cache_restore(saved_control);
}
