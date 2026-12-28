#include "memory/vm.h"
#include "platform.h"
#include "process/kernel_io.h"
#include "boot/memory.h"
#include "boot/runtime_files.h"
#include "machine.h"
#include "board.h"
#include "arm/arm.h"
#include "smp.h"
#include "arch/mmu.h"

/* ARMv7-A short descriptors, domain 0 Client, SCTLR.AFE=0, TEX remap on
 * (arch/arm/arm.h: the types are those without remap, with shareable
 * memory Inner Shareable; Krait's L1 data cache skips the Outer Shareable
 * memory S=1 gives without remap, so every load went to the L2).
 * ARM DDI0406C B3: small-page AP[2:0] = 001 kernel RW, 101 kernel RO,
 * 011 user RW, 110 user RO; XN bit 0. Normal memory uses TEX=001,C=B=0.
 * Code, immutable kernel data and explicitly CPU-private memory are cached.
 * User pages and their supervisor physical aliases use identical shareable
 * write-back attributes. Scanout and DMA remain non-cacheable.
 * The allocator's free pages are non-cacheable; transitions happen only while
 * no CPU can execute the owning address space. No device uses user pages as DMA.
 * The shared blocks are mapped with 1 MiB sections (vm_map_shared); private
 * memory has 4 KiB pages alone.
 * Translation tables are cached, and so are the table walks (TTBR0's TTB
 * flags, those of Linux's ARMv7 SMP setup): with the Multiprocessing
 * Extensions a write-back, inner shareable walk is coherent with the data
 * cache, so a table store needs only the barrier before its use. Uncached
 * walks cost every TLB miss two trips to DRAM. Table pages come from the
 * pool, aliased cached while they hold a table (vm_cpu_alloc's aliasing).
 * https://documentation-service.arm.com/static/5f8daeb7f86e16515cdb8c4e
 */
/* TTBR0's flags: IRGN write-back write-allocate (bit 6 with bit 0 clear), not
 * outer shareable (inner shareable with S), RGN write-back write-allocate,
 * shareable. */
#define TTB_FLAGS ((1u << 6) | (1u << 5) | (1u << 3) | (1u << 1))

static uint32_t kernel_root[4096] __attribute__((aligned(16384))) CPU_PRIVATE;
static struct vm_space kernel_space = {.root = kernel_root};
extern char __irq_guard[], __abort_guard[], __undef_guard[]; /* boot.S */

static uint32_t *table_for(uint32_t *root, uint32_t address) {
    unsigned index = address >> 20;
    if (!root[index]) {
        uint32_t *table = pages_alloc(1, 1);
        if (!table) return 0;
        root[index] = (uintptr_t)table | 1;
    }
    return (uint32_t *)(uintptr_t)(root[index] & 0xfffffc00u);
}

static bool kernel_map(uint32_t start, uint32_t size, uint32_t flags) {
    if (!size || start > UINT32_MAX - (size - 1)) return false;
    uint32_t last = (start + size - 1) & ~(PAGE_SIZE - 1);
    for (uint32_t p = start & ~(PAGE_SIZE - 1);; p += PAGE_SIZE) {
        uint32_t *table = table_for(kernel_root, p);
        if (!table) return false;
        table[(p >> 12) & 255] = p | SMALL | SHARED | flags;
        if (!(p & 0xfffff)) boot_progress_poll();
        if (p == last) return true;
    }
}

static void kernel_unmap(uintptr_t address) {
    uint32_t *table = table_for(kernel_root, address);
    if (!table) panic("kernel page table allocation failed");
    table[(address >> 12) & 255] = 0;
}

void arm_dcache_clean_invalidate_range(uintptr_t address, size_t bytes) {
    uint32_t ctr;
    __asm__ volatile("mrc p15, 0, %0, c0, c0, 1" : "=r"(ctr));
    unsigned line = 4u << ((ctr >> 16) & 15);
    __asm__ volatile("dsb ish" ::: "memory");
    for (uintptr_t at = address & ~(uintptr_t)(line - 1); at < address + bytes; at += line)
        /* Clean/invalidate to PoC also covers A53 revisions whose clean-only
         * operations require the stronger operation. Writers are quiescent. */
        __asm__ volatile("mcr p15, 0, %0, c7, c14, 1" : : "r"(at) : "memory");
    __asm__ volatile("dsb ish" ::: "memory");
}

void mmu_clean_page(uintptr_t address) { arm_dcache_clean_invalidate_range(address, PAGE_SIZE); }

pte_t *mmu_kernel_entry(uintptr_t address) {
    pte_t *table = table_for(kernel_root, address);
    return table ? &table[(address >> 12) & 255] : 0;
}

/* NULL selects the kernel. */
static void vm_switch(const struct vm_space *space) {
    uintptr_t root = (uintptr_t)(space ? space : &kernel_space)->root | TTB_FLAGS;
    uint32_t zero = 0;
    /* The ISB makes the new TTBR0 visible to table walks before the TLB is
     * invalidated, so walks of the old tables cannot refill it afterwards. */
    __asm__ volatile("dsb sy\n mcr p15, 0, %0, c2, c0, 0\n isb\n"
                     "mcr p15, 0, %1, c8, c7, 0\n dsb sy\n isb"
                     :
                     : "r"(root), "r"(zero)
                     : "memory");
}

/* SCTLR.WXN makes every writable page execute-never, whatever its entry
 * says. A CPU runs without it only in a space with writable code, the
 * engine's JIT window (kernel/memory/vm.h), and until it next enters a space
 * without: the kernel's own writable mappings are all XN, and the tables of
 * user pages PXN. A TLB may keep the bit's effect with an entry, so none
 * stays when it changes. */
static bool writable_code_allow(bool allow) {
    uint32_t control, zero = 0;
    __asm__ volatile("mrc p15, 0, %0, c1, c0, 0" : "=r"(control));
    if (!(control & (1u << 19)) == allow) return false;
    __asm__ volatile("dsb sy\n mcr p15, 0, %0, c1, c0, 0\n isb\n"
                     "mcr p15, 0, %1, c8, c7, 0\n dsb sy\n isb"
                     :
                     : "r"(control ^ (1u << 19)), "r"(zero)
                     : "memory");
    return true;
}

/* The space got its writable code while this CPU was in it, with WXN. */
bool mmu_writable_code_fault(const struct vm_space *space) {
    return space->writable_code && writable_code_allow(true);
}

void vm_enter(const struct vm_space *space, bool flush) {
    writable_code_allow(space->writable_code);
    if (flush) {
        vm_switch(space);
        arm_instruction_sync();
        return;
    }
    __asm__ volatile("dsb sy\n mcr p15, 0, %0, c2, c0, 0\n isb"
                     :
                     : "r"((uintptr_t)space->root | TTB_FLAGS)
                     : "memory");
}

void vm_leave(void) {
    /* Keep the user entries: user and kernel addresses are disjoint, the kernel
     * reaches user memory only through physical aliases, and entering another
     * space or a later epoch flushes them first. */
    __asm__ volatile("dsb sy\n mcr p15, 0, %0, c2, c0, 0\n isb"
                     :
                     : "r"((uintptr_t)kernel_space.root | TTB_FLAGS)
                     : "memory");
}

static bool enable_translation(bool secondary) {
    uint32_t control = arm_cache_control(), zero = 0, domain = 1, cpacr = 0x00f00000;
    /* Boot contract: MMU and data cache off; on CPU 0 translation may be on
     * already, behind the Nexus 5's early tables (arch/arm32/boot_cache.c),
     * which map the kernel where these do. */
    if ((control & 4) || ((control & 1) && (secondary || !arm_boot_cache_early()))) return false;
#ifndef SOS2_BOARD_NEXUS5
    /* ARM32 A15/A53 ACTLR.SMP, matching the vendor's __v7_ca53mp_setup.
     * Shared user mappings participate in CPU coherency; DMA is kept separate.
     * Krait (the Nexus 5) has no such bit: Linux's __krait_proc_info setup
     * leaves its implementation-defined ACTLR alone. */
    uint32_t auxiliary;
    __asm__ volatile("mrc p15, 0, %0, c1, c0, 1" : "=r"(auxiliary));
    if (!(auxiliary & 64)) {
        auxiliary |= 64;
        __asm__ volatile("mcr p15, 0, %0, c1, c0, 1\n isb" : : "r"(auxiliary) : "memory");
    }
#endif
    if (secondary) arm_dcache_invalidate_local();
    else arm_dcache_invalidate_all();
    arm_instruction_sync();
    /* CNTKCTL.PL0VCTEN only: user code may read the virtual count and its
     * frequency (the kernel's monotonic clock) without a syscall. Timer
     * registers and the physical count stay privileged. */
    uint32_t user_counter = 2;
    __asm__ volatile("mcr p15, 0, %0, c2, c0, 2\n"  /* TTBCR.N=0, EAE=0 */
                     "mcr p15, 0, %2, c14, c1, 0\n" /* CNTKCTL */
                     "mcr p15, 0, %1, c3, c0, 0"
                     :
                     : "r"(zero), "r"(domain), "r"(user_counter)
                     : "memory");
    __asm__ volatile("mcr p15, 0, %0, c1, c0, 2\n isb" : : "r"(cpacr) : "memory");
    arm_memory_types();
    vm_switch(0);
    __asm__ volatile("dsb sy\n mcr p15, 0, %0, c1, c0, 0\n isb"
                     :
                     : "r"(arm_translated(control, true))
                     : "memory");
    return true;
}

bool vm_secondary_init(void) { return enable_translation(true); }

bool vm_init(const struct platform_devices *d) {
    /* The board's handoff found the kernel, the device tree, the ramdisk
     * (now the resources) and the framebuffer in RAM and apart
     * (kernel/boot/memory.c); the pool is clear of them all. */
    const struct machine *machine = machine_get();
    uintptr_t start = (uintptr_t)__image_start, end = (uintptr_t)__image_end;
    uintptr_t resources = runtime_files_base();
    uint32_t resource_size = runtime_files_size();
    uintptr_t pool_start;
    size_t pool_size;
    if (!machine->device_count || !boot_memory_arena(d, &pool_start, &pool_size)) return false;
    uintptr_t pool_end = pool_start + pool_size;
    for (unsigned i = 0; i < machine->device_count; ++i) {
        const struct machine_mapping *r = &machine->devices[i];
        uint64_t finish = (uint64_t)r->start + r->size;
        if ((r->start < end && start < finish) || (r->start < pool_end && pool_start < finish))
            return false;
    }
    if (!pages_init((void *)pool_start, pool_size)) return false;
    memset(kernel_root, 0, sizeof(kernel_root));
    if (!kernel_map(start, (uintptr_t)__text_end - start, CACHED | KERNEL_RO) ||
        !kernel_map((uintptr_t)__text_end, __rodata_end - __text_end, CACHED | KERNEL_RO | XN) ||
        !kernel_map((uintptr_t)__rodata_end, __image_end - __rodata_end, NORMAL | KERNEL_RW | XN))
        return false;
    if (!kernel_map((uintptr_t)__cpu_private_start, __cpu_private_end - __cpu_private_start,
                    CACHED | KERNEL_RW | XN) ||
        !kernel_map((uintptr_t)__stack_guard, __image_end - __stack_guard,
                    CACHED | KERNEL_RW | XN))
        return false;
    if (!kernel_map(pool_start, pool_size, NORMAL | KERNEL_RW | XN)) return false;
    /* Cached: the resources are immutable from here. They arrived with the
     * MMU off (a ramdisk, or read from the eMMC), or were decoded through
     * boot_cache.c, which cleans them to the point of coherency; nothing
     * writes them again, and the processes' mappings of the code in them
     * (vm_shared_adopt) are cached too. */
    if (resource_size && !kernel_map(resources, resource_size, CACHED | KERNEL_RO | XN))
        return false;
    for (unsigned i = 0; i < machine->device_count; ++i) {
        const struct machine_mapping *r = &machine->devices[i];
        if (!kernel_map(r->start, r->size, DEVICE | KERNEL_RW | XN)) return false;
    }
    if (d->framebuffer_size && !kernel_map((uintptr_t)d->framebuffer.pixels,
                                           (uint32_t)d->framebuffer_size, NORMAL | KERNEL_RW | XN))
        return false;
    kernel_unmap((uintptr_t)__stack_guard);
    kernel_unmap((uintptr_t)__irq_guard);
    kernel_unmap((uintptr_t)__abort_guard);
    kernel_unmap((uintptr_t)__undef_guard);
    kernel_unmap((uintptr_t)kernel_io_stack);
    for (unsigned cpu = 1; cpu < CPU_MAX; ++cpu)
        for (unsigned page = 0; page < 8; page += 2)
            kernel_unmap((uintptr_t)cpu_stacks[cpu - 1] + page * PAGE_SIZE);
    /* The kernel's own tables came from the pool with the data cache off;
     * like every table from here on, they are cached (the root is in the
     * cached CPU-private section). */
    for (unsigned i = 0; i < 4096; ++i) {
        if ((kernel_root[i] & 3) != 1) continue;
        uintptr_t table = kernel_root[i] & 0xfffffc00u;
        *mmu_kernel_entry(table) |= CACHED;
    }
    return enable_translation(false);
}

bool vm_create(struct vm_space *s) {
    *s = (struct vm_space){0};
    s->root = pages_alloc(4, 4);
    if (!s->root) return false;
    for (unsigned i = 0; i < 4; ++i) mmu_alias((uintptr_t)s->root + i * PAGE_SIZE, true);
    memcpy(s->root, kernel_root, sizeof(kernel_root));
    return true;
}

void mmu_free_root(struct vm_space *s) { vm_cpu_free(s->root, 4); }

user_ptr vm_map_device(struct vm_space *s, uintptr_t physical, unsigned count, uintptr_t guard) {
    if (!count || count >= (USER_HEAP_END - USER_HEAP_BASE) / PAGE_SIZE ||
        ((physical | guard) & (PAGE_SIZE - 1)))
        return 0;
    /* The process's threads may be mapping memory on other CPUs. */
    spin_lock(&s->ranges);
    user_ptr start = vm_device_range(s, count + 1);
    /* Normal non-cacheable, as the GPU's SMMU maps them: no cache holds
     * them, so neither side needs maintenance, and no alias is cached. */
    for (unsigned i = 0; start && i <= count; ++i)
        *vm_entry(s, start + i * PAGE_SIZE, false) =
            (i < count ? (physical + i * PAGE_SIZE) | USER_RW : guard | USER_RO) | SMALL | NORMAL |
            SHARED | XN;
    spin_unlock(&s->ranges);
    return start;
}

void vm_unmap_device(struct vm_space *s, user_ptr address, unsigned count) {
    spin_lock(&s->ranges);
    for (unsigned i = 0; i <= count; ++i) {
        pte_t *pte = vm_entry(s, address + i * PAGE_SIZE, false);
        if (!pte || !pte_device(*pte)) panic("device mapping corrupt");
        *pte = 0;
    }
    __asm__ volatile("dsb ishst" ::: "memory");
    /* TLBIMVAIS: each entry, on every CPU, for global user entries; or
     * TLBIALLIS for many. */
    if (count < 64) {
        for (uint32_t at = address; at <= address + count * PAGE_SIZE; at += PAGE_SIZE)
            __asm__ volatile("mcr p15, 0, %0, c8, c3, 1" : : "r"(at) : "memory");
    } else {
        __asm__ volatile("mcr p15, 0, %0, c8, c3, 0" : : "r"(0) : "memory");
    }
    __asm__ volatile("dsb ish\n isb" ::: "memory");
    vm_room_freed(s, address);
    spin_unlock(&s->ranges);
    vm_epoch_advance();
}
