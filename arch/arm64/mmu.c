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

/* VMSAv8-64 stage 1 with 4 KiB pages and 39-bit addresses (TCR_EL1.T0SZ 25):
 * level 1 entries cover 1 GiB, level 2 2 MiB, level 3 one page. Each address
 * space has one level 1 root in TTBR0_EL1 holding the identity-mapped kernel
 * (global, EL1 only) and, from USER_BASE, its own user tables; TTBR1_EL1
 * walks are disabled. The memory types are arch/arm32/mmu.c's, as MAIR_EL1
 * attributes: 0 Device-nGnRE, 1 Normal non-cacheable, 2 Normal write-back.
 * Code, immutable kernel data and explicitly CPU-private memory are cached.
 * User pages and their supervisor physical aliases use identical shareable
 * write-back attributes. Scanout and DMA remain non-cacheable. The
 * allocator's free pages are non-cacheable; transitions happen only while no
 * CPU can execute the owning address space. No device uses user pages as DMA.
 * The shared blocks are mapped with 2 MiB level 2 blocks, as arch/arm32/mmu.c
 * maps them with sections.
 * Translation tables are cached and walked through the caches (TCR_EL1's
 * IRGN0/ORGN0 write-back, inner shareable), which keeps walks coherent with
 * the stores that change tables; uncached walks cost every TLB miss up to
 * three trips to DRAM. Table pages come from the pool, aliased cached while
 * they hold a table, as vm_cpu_alloc's buffers are.
 * https://developer.arm.com/documentation/101811/latest
 */
#define ENTRIES 512
_Static_assert(USER_BASE % 0x40000000 == 0 && USER_END % 0x40000000 == 0 &&
                   USER_END <= (1ull << 39),
               "user window: whole level 1 entries inside the 39-bit space");

static pte_t kernel_root[ENTRIES] __attribute__((aligned(4096))) CPU_PRIVATE;
/* Tables are allocated cached once vm_init has made the kernel's own cached. */
static bool tables_cached;
static struct vm_space kernel_space = {.root = kernel_root};

static unsigned index_at(uint64_t address, unsigned level) {
    return (unsigned)(address >> (39 - 9 * level)) & (ENTRIES - 1);
}

/* The next-level table an entry points to, allocated if absent and wanted. */
static pte_t *next_table(pte_t *entry, bool allocate, pte_t flags) {
    if ((*entry & 3) != DESCRIPTOR) {
        if (!allocate || *entry) return 0; /* A block has no table. */
        pte_t *table = tables_cached ? vm_cpu_alloc(1) : pages_alloc(1, 1);
        if (!table) return 0;
        /* Zeroed before it is linked: a mapping may add tables while the
         * process's other threads run (kernel/process/process.c). */
        __asm__ volatile("dsb ishst" ::: "memory");
        *entry = (uintptr_t)table | DESCRIPTOR | flags;
    }
    return (pte_t *)(uintptr_t)(*entry & ADDRESS);
}

/* The level 3 table that maps address in root. */
static pte_t *leaf_table(pte_t *root, uint64_t address, bool allocate, pte_t flags) {
    pte_t *level2 = next_table(&root[index_at(address, 1)], allocate, flags);
    return level2 ? next_table(&level2[index_at(address, 2)], allocate, flags) : 0;
}

static bool kernel_map(uintptr_t start, uintptr_t size, pte_t flags) {
    if (!size || start > UINTPTR_MAX - (size - 1)) return false;
    uintptr_t last = (start + size - 1) & ~(uintptr_t)(PAGE_SIZE - 1);
    for (uintptr_t p = start & ~(uintptr_t)(PAGE_SIZE - 1);; p += PAGE_SIZE) {
        pte_t *table = leaf_table(kernel_root, p, true, 0);
        if (!table) return false;
        table[index_at(p, 3)] = p | DESCRIPTOR | SHARED | ACCESSED | flags;
        if (!(p & 0xfffff)) boot_progress_poll();
        if (p == last) return true;
    }
}

static void kernel_unmap(uintptr_t address) {
    pte_t *table = leaf_table(kernel_root, address, true, 0);
    if (!table) panic("kernel page table allocation failed");
    table[index_at(address, 3)] = 0;
}

static unsigned data_line(void) {
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    return 4u << ((ctr >> 16) & 15);
}

void mmu_clean_page(uintptr_t address) {
    unsigned line = data_line();
    __asm__ volatile("dsb ish" ::: "memory");
    for (uintptr_t at = address; at < address + PAGE_SIZE; at += line)
        /* Clean and invalidate to the point of coherency; writers are quiescent. */
        __asm__ volatile("dc civac, %0" : : "r"(at) : "memory");
    __asm__ volatile("dsb ish" ::: "memory");
}

pte_t *mmu_kernel_entry(uintptr_t address) {
    pte_t *table = leaf_table(kernel_root, address, false, 0);
    return table ? &table[index_at(address, 3)] : 0;
}

/* NULL selects the kernel. */
static void vm_switch(const struct vm_space *space) {
    uintptr_t root = (uintptr_t)(space ? space : &kernel_space)->root;
    /* The ISB makes the new TTBR0 visible to table walks before the TLB is
     * invalidated, so walks of the old tables cannot refill it afterwards. */
    __asm__ volatile("dsb sy\n msr ttbr0_el1, %0\n isb\n tlbi vmalle1\n dsb sy\n isb"
                     :
                     : "r"(root)
                     : "memory");
}

void vm_enter(const struct vm_space *space, bool flush) {
    if (flush) {
        vm_switch(space);
        arm_instruction_sync();
        return;
    }
    __asm__ volatile("dsb sy\n msr ttbr0_el1, %0\n isb" : : "r"((uintptr_t)space->root) : "memory");
}

void vm_leave(void) {
    /* Keep the user entries: user and kernel addresses are disjoint, the kernel
     * reaches user memory only through physical aliases, and entering another
     * space or a later epoch flushes them first. */
    __asm__ volatile("dsb sy\n msr ttbr0_el1, %0\n isb"
                     :
                     : "r"((uintptr_t)kernel_space.root)
                     : "memory");
}

/* SCTLR_EL1: MMU, data cache, stack alignment checks at EL1 and EL0,
 * instruction cache, EL0 DC ZVA, CTR_EL0 reads and cache maintenance (a JIT
 * cleans and invalidates its own code), untrapped EL0 WFI/WFE. WXN stays off
 * for the JIT window; vm_map and vm_protect keep W^X everywhere else. */
#define SCTLR_TRANSLATION \
    ((1u << 0) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 12) | (1u << 14) | (1u << 15) | \
     (1u << 16) | (1u << 18) | (1u << 26))

static bool enable_translation(bool secondary) {
    uint64_t control = arm_cache_control();
    if (control & 5) return false; /* Boot contract: MMU and data cache off. */
    if (secondary) arm_dcache_invalidate_local();
    else arm_dcache_invalidate_all();
    arm_instruction_sync();
    uint64_t mmfr0;
    __asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(mmfr0));
    /* T0SZ 25, write-back write-allocate inner shareable walks (IRGN0,
     * ORGN0, SH0), 4 KiB granule, TTBR1 walks disabled (EPD1), output
     * addresses as wide as the CPU's. */
    uint64_t tcr = 25 | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23) | ((mmfr0 & 7) << 32);
    /* CNTKCTL_EL1.EL0VCTEN only: user code may read the virtual count and its
     * frequency (the kernel's monotonic clock) without a syscall. Timer
     * registers and the physical count stay privileged. */
    uint64_t mair = 0x04 | (0x44 << 8) | (0xff << 16), user_counter = 2;
    __asm__ volatile("msr mair_el1, %0\n msr tcr_el1, %1\n msr cntkctl_el1, %2\n isb"
                     :
                     : "r"(mair), "r"(tcr), "r"(user_counter)
                     : "memory");
    vm_switch(0);
    control |= SCTLR_TRANSLATION;
    __asm__ volatile("dsb sy\n msr sctlr_el1, %0\n isb" : : "r"(control) : "memory");
    return true;
}

bool vm_secondary_init(void) { return enable_translation(true); }

static bool overlap(uint64_t start, uint64_t end, uint64_t other_start, uint64_t other_end) {
    return start < other_end && other_start < end;
}

/* At vm_init: the kernel's entry for a table page, made cached. */
static void cache_table(pte_t *table) {
    pte_t *pte = mmu_kernel_entry((uintptr_t)table);
    if (!pte) panic("kernel table unmapped");
    *pte = (*pte & ~ATTRIBUTE) | CACHED;
}

bool vm_init(const struct platform_devices *d) {
    /* The board's handoff found the kernel, the device tree, the ramdisk
     * (now the resources) and an inherited framebuffer in RAM and apart
     * (kernel/boot/memory.c). The page pool is every large stretch of RAM
     * the DTB reports that is free of them, the reservations between them
     * withheld: most of the tablet's 3 GB, which the firmware's reservations
     * split. */
    const struct machine *machine = machine_get();
    uintptr_t start = (uintptr_t)__image_start, end = (uintptr_t)__image_end;
    uintptr_t resources = runtime_files_base();
    uint32_t resource_size = runtime_files_size();
    struct memory_region pool[BOOT_POOL_REGIONS];
    unsigned regions = boot_memory_pool(d, (uint64_t)PAGE_POOL_PAGES * PAGE_SIZE, pool);
    if (!regions || !machine->device_count) return false;
    uint64_t total = 0;
    for (unsigned n = 0; n < regions; ++n) total += pool[n].size;
    for (unsigned i = 0; i < machine->device_count; ++i) {
        uint64_t low = machine->devices[i].start, high = low + machine->devices[i].size;
        if (overlap(start, end, low, high)) return false;
        for (unsigned n = 0; n < regions; ++n)
            if (overlap(pool[n].start, pool[n].start + pool[n].size, low, high)) return false;
    }
    uintptr_t pool_start = pool[0].start;
    uintptr_t pool_end = pool[regions - 1].start + pool[regions - 1].size;
    if (total < (256u << 20) || !pages_init((void *)pool_start, pool_end - pool_start))
        return false;
    for (unsigned n = 1; n < regions; ++n) {
        uintptr_t gap = pool[n - 1].start + pool[n - 1].size;
        if (pool[n].start > gap && !pages_withhold((void *)gap, pool[n].start - gap)) return false;
    }
    memset(kernel_root, 0, sizeof(kernel_root));
    if (!kernel_map(start, (uintptr_t)__text_end - start, CACHED | KERNEL_RO | UXN) ||
        !kernel_map((uintptr_t)__text_end, (uintptr_t)(__rodata_end - __text_end),
                    CACHED | KERNEL_RO | XN) ||
        !kernel_map((uintptr_t)__rodata_end, (uintptr_t)(__image_end - __rodata_end),
                    NORMAL | KERNEL_RW | XN))
        return false;
    if (!kernel_map((uintptr_t)__cpu_private_start,
                    (uintptr_t)(__cpu_private_end - __cpu_private_start),
                    CACHED | KERNEL_RW | XN) ||
        !kernel_map((uintptr_t)__stack_guard, (uintptr_t)(__image_end - __stack_guard),
                    CACHED | KERNEL_RW | XN))
        return false;
    for (unsigned n = 0; n < regions; ++n)
        if (!kernel_map(pool[n].start, pool[n].size, NORMAL | KERNEL_RW | XN)) return false;
    /* Cached: the resources are immutable from here. They arrived cleaned to
     * the point of coherency (loaded with the MMU off, or decoded through
     * boot_cache.c), nothing writes them again and no device reads them, and
     * the processes' mappings of the code in them (vm_shared_adopt) are
     * cached too. */
    if (resource_size && !kernel_map(resources, resource_size, CACHED | KERNEL_RO | XN))
        return false;
    for (unsigned i = 0; i < machine->device_count; ++i) {
        const struct machine_mapping *r = &machine->devices[i];
        if (!kernel_map(r->start, r->size, DEVICE | KERNEL_RW | XN)) return false;
    }
    /* An inherited scanout (LK's on the tablet) stays mapped non-cacheable. */
    if (d->framebuffer_size && !kernel_map((uintptr_t)d->framebuffer.pixels, d->framebuffer_size,
                                           NORMAL | KERNEL_RW | XN))
        return false;
    kernel_unmap((uintptr_t)__stack_guard);
    kernel_unmap((uintptr_t)kernel_io_stack);
    for (unsigned cpu = 1; cpu < CPU_MAX; ++cpu) kernel_unmap((uintptr_t)cpu_stacks[cpu - 1]);
    for (unsigned cpu = 0; cpu < CPU_MAX; ++cpu) kernel_unmap((uintptr_t)arm_exception_stacks[cpu]);
    /* The kernel's own tables came from the pool with the data cache off;
     * like every table from here on, they are cached (the root is in the
     * cached CPU-private section). */
    for (unsigned i = 0; i < ENTRIES; ++i) {
        pte_t *level2 = next_table(&kernel_root[i], false, 0);
        if (!level2) continue;
        cache_table(level2);
        for (unsigned j = 0; j < ENTRIES; ++j) {
            pte_t *table = next_table(&level2[j], false, 0);
            if (table) cache_table(table);
        }
    }
    tables_cached = true;
    return enable_translation(false);
}

bool vm_create(struct vm_space *s) {
    *s = (struct vm_space){0};
    s->root = vm_cpu_alloc(1);
    if (!s->root) return false;
    memcpy(s->root, kernel_root, sizeof(kernel_root));
    return true;
}

pte_t *mmu_slot(const struct vm_space *s, user_ptr address, bool make) {
    pte_t *level2 = next_table(&s->root[index_at(address, 1)], make, PXN_TABLE);
    return level2 ? &level2[index_at(address, 2)] : 0;
}

void mmu_free_root(struct vm_space *s) {
    for (unsigned i = index_at(USER_BASE, 1); i <= index_at(USER_END - 1, 1); ++i) {
        pte_t *level2 = next_table(&s->root[i], false, 0);
        if (level2) vm_cpu_free(level2, 1);
    }
    vm_cpu_free(s->root, 1);
}
