#include "vm.h"
#include "platform.h"
#include "kernel_io.h"
#include "boot_memory.h"
#include "runtime_files.h"
#include "machine.h"
#include "boot_progress.h"
#include "arm_cache.h"
#include "smp.h"

/* ARMv7-A short descriptors, domain 0 Client, SCTLR.AFE=0, TEX remap on
 * (include/arm_cache.h: the types are those without remap, with shareable
 * memory Inner Shareable; Krait's L1 data cache skips the Outer Shareable
 * memory S=1 gives without remap, so every load went to the L2).
 * ARM DDI0406C B3: small-page AP[2:0] = 001 kernel RW, 101 kernel RO,
 * 011 user RW, 110 user RO; XN bit 0. Normal memory uses TEX=001,C=B=0.
 * Code, immutable kernel data and explicitly CPU-private memory are cached.
 * User pages and their supervisor physical aliases use identical shareable
 * write-back attributes. Scanout and DMA remain non-cacheable.
 * The allocator's free pages are non-cacheable; transitions happen only while
 * no CPU can execute the owning address space. No device uses user pages as DMA.
 * The shared engine is mapped with 1 MiB sections (vm_map_shared), and so is
 * every whole aligned megabyte of a private mapping, the heaps', whose first
 * touch finds contiguous memory (vm_fault): with 4 KiB pages alone the
 * Nexus 5 spent a large part of its time walking tables. Software reads
 * every private megabyte's table through vm_space.tables, never through the
 * root, where a section may stand for it (folded) and an entry is briefly
 * absent while it changes size; whatever changes an entry of a folded table
 * unfolds it first.
 * Translation tables are cached, and so are the table walks (TTBR0's TTB
 * flags, those of Linux's ARMv7 SMP setup): with the Multiprocessing
 * Extensions a write-back, inner shareable walk is coherent with the data
 * cache, so a table store needs only the barrier before its use. Uncached
 * walks cost every TLB miss two trips to DRAM. Table pages come from the
 * pool, aliased cached while they hold a table (vm_cpu_alloc's aliasing).
 * https://documentation-service.arm.com/static/5f8daeb7f86e16515cdb8c4e
 */
enum {
    SMALL = 2,
    XN = 1,
    NORMAL = 1 << 6,
    CACHED = (1 << 6) | (3 << 2),
    SHARED = 1 << 10,
    KERNEL_RW = 1 << 4,
    KERNEL_RO = (1 << 9) | (1 << 4),
    USER_RW = 3 << 4,
    USER_RO = (1 << 9) | (2 << 4),
    DEVICE = 1 << 2,
    /* TTBR0: IRGN write-back write-allocate (bit 6 with bit 0 clear), not
     * outer shareable (inner shareable with S), RGN write-back
     * write-allocate, shareable. */
    TTB_FLAGS = (1 << 6) | (1 << 5) | (1 << 3) | (1 << 1),
    /* Invalid small-page entries (bits 1:0 clear, the rest ignored by
     * walks; include/vm.h): LAZY awaits its first touch, with the
     * permissions its page will have from LAZY_SHIFT up; of a range being
     * unmapped, FREEING holds the page its retired translation mapped and
     * RETIRED held one freed since, or was lazy. */
    LAZY = 1 << 2,
    FREEING = 1 << 3,
    RETIRED = (1 << 2) | (1 << 3),
    LAZY_SHIFT = 4
};

/* A section's first-level descriptor (ARM DDI0406C B3.5.1): bits 1:0 = 10,
 * or 11 with PXN, which takes ID_MMFR0.VMSA >= 4. */
enum {
    TABLE = 1,
    SECTION = 2,
    SECTION_PXN = 1,
    SECTION_CACHED = (1 << 12) | (3 << 2),
    SECTION_SHARED = 1 << 16,
    SECTION_USER_RO = (1 << 15) | (2 << 10),
    SECTION_USER_RW = 3 << 10,
    SECTION_XN = 1 << 4,
    SECTION_PAGES = 256
};

static uint32_t kernel_root[4096] __attribute__((aligned(16384), section(".cpu_private")));
static struct vm_space kernel_space = {.root = kernel_root};
extern char __image_start[], __image_end[], __text_end[], __rodata_end[];
extern char __page_pool_start[], __page_pool_end[];
extern char __stack_guard[], __irq_guard[], __abort_guard[], __undef_guard[];
extern char __cpu_private_start[], __cpu_private_end[], __exception_stack_top[];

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

static void clean_user_page(uintptr_t address) {
    arm_dcache_clean_invalidate_range(address, PAGE_SIZE);
}

/* Never writable and executable at once: ARM32 has no JIT window. */
static bool user_permissions(unsigned permissions) {
    return (permissions & (VM_WRITE | VM_EXEC)) != (VM_WRITE | VM_EXEC);
}

/* A GPU buffer's page (vm_map_device): the only user entries that are not
 * write-back cached. */
static bool device_entry(uint32_t pte) { return (pte & SMALL) && (pte & CACHED) == NORMAL; }

/* A private page's entry. No permissions make it kernel-only: mapped and
 * counted, but inaccessible to the process. */
static uint32_t user_pte(uintptr_t physical, unsigned permissions) {
    return physical | SMALL | CACHED | SHARED |
           (permissions ? ((permissions & VM_WRITE) ? USER_RW : USER_RO) : KERNEL_RW) |
           ((permissions & VM_EXEC) ? 0 : XN);
}

/* The heap, for page-granular allocation and release. */
static bool allocation_range(user_ptr lower, user_ptr upper) {
    return lower < upper && lower >= USER_HEAP_BASE && upper <= USER_HEAP_END;
}

static void user_alias(uintptr_t address, bool cached) {
    uint32_t *table = table_for(kernel_root, address);
    if (!table) panic("missing user physical alias");
    uint32_t *pte = &table[(address >> 12) & 255], old = *pte;
    if ((old & ~4095u) != address || !(old & SMALL)) panic("invalid user physical alias");
    if (!cached) clean_user_page(address);
    /* Break before changing attributes. These shared kernel L2 tables are
     * referenced by every address space; invalidate the global alias on all
     * CPUs before installing its new memory type. */
    *pte = 0;
    __asm__ volatile("dsb ishst\n mcr p15, 0, %0, c8, c3, 1\n dsb ish\n isb"
                     :
                     : "r"(address)
                     : "memory");
    *pte = (old & ~CACHED) | (cached ? CACHED : NORMAL);
    __asm__ volatile("dsb ishst\n isb" ::: "memory");
    /* Lines may have been allocated speculatively before the break took
     * effect, and pages are zeroed through the uncached alias. Remove them
     * after the change in both directions (Arm mismatched-attribute rules),
     * or a reused page could read its previous owner's data. */
    clean_user_page(address);
}

static void free_user_page(uintptr_t address) {
    user_alias(address, false);
    if (!pages_free((void *)address, 1)) panic("user page ownership corrupt");
}

static bool lazy(uint32_t entry) { return (entry & (3 | RETIRED)) == LAZY; }

static uint32_t lazy_entry(unsigned permissions) { return LAZY | permissions << LAZY_SHIFT; }

static unsigned lazy_permissions(uint32_t entry) { return (entry >> LAZY_SHIFT) & 7; }

void *vm_cpu_alloc(unsigned count) {
    void *buffer = pages_alloc(count, 1);
    if (buffer)
        for (unsigned i = 0; i < count; ++i)
            user_alias((uintptr_t)buffer + (uintptr_t)i * PAGE_SIZE, true);
    return buffer;
}

/* A translation table's pages, aligned to their count, aliased cached for
 * the cached walks; vm_cpu_free returns them. */
static void *table_alloc(unsigned count) {
    void *table = pages_alloc(count, count);
    if (table)
        for (unsigned i = 0; i < count; ++i)
            user_alias((uintptr_t)table + (uintptr_t)i * PAGE_SIZE, true);
    return table;
}

void vm_cpu_free(void *buffer, unsigned count) {
    /* Flush while the buffer is still owned. Free pages must have their
     * original uncached mapping before they can become DMA. */
    for (unsigned i = 0; i < count; ++i)
        user_alias((uintptr_t)buffer + (uintptr_t)i * PAGE_SIZE, false);
    if (!pages_free(buffer, count)) panic("CPU buffer ownership corrupt");
}

/* Mapping epoch: advanced (by the boot CPU, while that space is quiescent)
 * whenever a user mapping is removed, downgraded or made executable, user code
 * changes, or an address space is destroyed. Adding mappings never needs it:
 * TLBs do not cache faulting entries, and a first touch's executable page
 * has every CPU's instruction cache invalidated (vm_fault). A CPU that
 * re-enters the same space at the same epoch may keep its TLB entries,
 * instruction cache and branch state.
 * It has 64 bits so it never repeats, kept as two words with plain accesses
 * and barriers: CPU 0 is its only writer, and the phone's kernel data is
 * non-cacheable, where exclusive instructions are not guaranteed to work. */
static uint32_t epoch_low, epoch_high;

static void epoch_advance(void) {
    __asm__ volatile("dmb ish" ::: "memory");
    uint32_t low = __atomic_load_n(&epoch_low, __ATOMIC_RELAXED) + 1;
    if (!low) {
        __atomic_store_n(&epoch_high, __atomic_load_n(&epoch_high, __ATOMIC_RELAXED) + 1,
                         __ATOMIC_RELAXED);
        __asm__ volatile("dmb ish" ::: "memory");
    }
    __atomic_store_n(&epoch_low, low, __ATOMIC_RELAXED);
}

uint64_t vm_epoch(void) {
    uint32_t high, low;
    do {
        high = __atomic_load_n(&epoch_high, __ATOMIC_RELAXED);
        __asm__ volatile("dmb ish" ::: "memory");
        low = __atomic_load_n(&epoch_low, __ATOMIC_RELAXED);
        __asm__ volatile("dmb ish" ::: "memory");
    } while (high != __atomic_load_n(&epoch_high, __ATOMIC_RELAXED));
    return (uint64_t)high << 32 | low;
}

static void vm_switch(const struct vm_space *space); /* NULL selects the kernel. */

void vm_enter(const struct vm_space *space, bool flush) {
    if (flush) {
        vm_switch(space);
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
    /* AFE off. */
    control &= ~(1u << 29);
    /* TEX remap, XP, WXN (no page is writable and executable), I-cache,
     * branch prediction, D-cache, MMU. */
    control |= ARM_SCTLR_TRE | (1u << 23) | (1u << 19) | (1u << 12) | (1u << 11) | 5;
    __asm__ volatile("dsb sy\n mcr p15, 0, %0, c1, c0, 0\n isb" : : "r"(control) : "memory");
    return true;
}

bool vm_secondary_init(void) { return enable_translation(true); }

bool vm_init(const struct platform_devices *d, uintptr_t dtb) {
    const struct machine *machine = machine_get();
    uintptr_t start = (uintptr_t)__image_start, end = (uintptr_t)__image_end;
    uintptr_t pool_start = (uintptr_t)__page_pool_start, pool_end = (uintptr_t)__page_pool_end;
#ifdef SOS2_PHONE
    if (runtime_files_size()) {
        size_t size;
        if (!phone_browser_arena(d, dtb, start, end, &pool_start, &size)) return false;
        pool_end = pool_start + size;
    }
#endif
    if (!machine->device_count || end <= start || !fdt_range_in_ram(d, start, end - start) ||
        dtb > UINT32_MAX - d->dtb_size || (start < USER_END && end > USER_BASE))
        return false;
    if (pool_end <= pool_start || !fdt_range_in_ram(d, pool_start, pool_end - pool_start))
        return false;
    if (pool_start < USER_END && pool_end > USER_BASE) return false;
    for (size_t i = 0; i < d->reserved_region_count; ++i) {
        const struct memory_region *r = &d->reserved_regions[i];
        if (r->size > UINT64_MAX - r->start || (start < r->start + r->size && r->start < end) ||
            (pool_start < r->start + r->size && r->start < pool_end))
            return false;
    }
    if (dtb < end && start < dtb + d->dtb_size) return false;
    if (dtb < pool_end && pool_start < dtb + d->dtb_size) return false;
    for (unsigned i = 0; i < machine->device_count; ++i) {
        const struct machine_mapping *r = &machine->devices[i];
        uint64_t finish = (uint64_t)r->start + r->size;
        if ((r->start < end && start < finish) || (r->start < pool_end && pool_start < finish))
            return false;
    }
#ifdef SOS2_PHONE
    uintptr_t fb = (uintptr_t)d->framebuffer.pixels;
    uint64_t fb_end = (uint64_t)fb + d->framebuffer_size;
    if (!d->has_framebuffer || !d->framebuffer_size || d->framebuffer_size > UINT32_MAX ||
        !fdt_range_in_ram(d, fb, d->framebuffer_size) || fb_end > UINT32_MAX ||
        (fb < USER_END && fb_end > USER_BASE) || (fb < end && start < fb_end) ||
        (fb < pool_end && pool_start < fb_end) || (fb < dtb + d->dtb_size && dtb < fb_end))
        return false;
#endif
    uintptr_t resources = runtime_files_base();
    uint32_t resource_size = runtime_files_size();
    if (resource_size && ((resources < end && start < resources + resource_size) ||
                          (resources < pool_end && pool_start < resources + resource_size)))
        return false;
    if (!pages_init((void *)pool_start, pool_end - pool_start)) return false;
    memset(kernel_root, 0, sizeof(kernel_root));
    if (!kernel_map(start, (uintptr_t)__text_end - start, CACHED | KERNEL_RO) ||
        !kernel_map((uintptr_t)__text_end, __rodata_end - __text_end, CACHED | KERNEL_RO | XN) ||
        !kernel_map((uintptr_t)__rodata_end, __image_end - __rodata_end, NORMAL | KERNEL_RW | XN))
        return false;
    if (!kernel_map((uintptr_t)__cpu_private_start, __cpu_private_end - __cpu_private_start,
                    CACHED | KERNEL_RW | XN) ||
        !kernel_map((uintptr_t)__stack_guard, __exception_stack_top - __stack_guard,
                    CACHED | KERNEL_RW | XN))
        return false;
    if (!kernel_map(pool_start, pool_end - pool_start, NORMAL | KERNEL_RW | XN)) return false;
    /* Cached: the resources are immutable from here. They arrived with the
     * MMU off (a ramdisk, or read from the eMMC), or were decoded through
     * boot_cache.c, which cleans them to the point of coherency; nothing
     * writes them again, and this is their only mapping. The engine block
     * is copied from them. */
    if (resource_size && !kernel_map(resources, resource_size, CACHED | KERNEL_RO | XN))
        return false;
    for (unsigned i = 0; i < machine->device_count; ++i) {
        const struct machine_mapping *r = &machine->devices[i];
        if (!kernel_map(r->start, r->size, DEVICE | KERNEL_RW | XN)) return false;
    }
#ifdef SOS2_PHONE
    if (!kernel_map(fb, (uint32_t)d->framebuffer_size, NORMAL | KERNEL_RW | XN)) return false;
#endif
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
        uint32_t *pte = &table_for(kernel_root, table)[(table >> 12) & 255];
        *pte = (*pte & ~CACHED) | CACHED;
    }
    if (!enable_translation(false)) return false;
    return true;
}

static uintptr_t shared_base;
static unsigned shared_pages, shared_users;
static bool shared_adopted; /* The resources' own pages */

static bool shared_page(uintptr_t physical) {
    return shared_pages && physical - shared_base < (uintptr_t)shared_pages * PAGE_SIZE;
}

/* The block holds ~90 MiB of engine code. The service worker builds and
 * frees it, yielding every 64 KiB so the desktop keeps running meanwhile. */
void *vm_shared_create(unsigned pages) {
    if (shared_pages || !pages) return 0;
    /* Aligned for sections; unaligned takes 4 KiB pages. */
    unsigned char *block = pages_reserve(pages, SECTION_PAGES);
    if (!block) block = pages_reserve(pages, 1);
    if (!block) return 0;
    for (unsigned i = 0; i < pages; ++i) {
        user_alias((uintptr_t)block + (uintptr_t)i * PAGE_SIZE, true);
        memset(block + (size_t)i * PAGE_SIZE, 0, PAGE_SIZE);
        if ((i & 15) == 15) kernel_io_wait();
    }
    shared_base = (uintptr_t)block;
    shared_pages = pages;
    return block;
}

void vm_shared_publish(void) {
    /* Publish to the point of coherency; the epoch makes every CPU invalidate
     * its instruction cache before running a space again. */
    for (unsigned i = 0; i < shared_pages; ++i) {
        clean_user_page(shared_base + (uintptr_t)i * PAGE_SIZE);
        if ((i & 15) == 15) kernel_io_wait();
    }
    epoch_advance();
}

bool vm_shared_adopt(const void *data, unsigned pages) {
    uintptr_t base = (uintptr_t)data, start = runtime_files_base();
    uint32_t size = runtime_files_size();
    if (shared_pages || !pages || !size || (base & (0x100000u - 1)) || base < start ||
        base - start > size || pages > (size - (base - start)) / PAGE_SIZE)
        return false;
    /* The resources are cached and were cleaned to the point of coherency as
     * they arrived (vm_init); the epoch has every CPU invalidate its
     * instruction cache before running them. */
    shared_base = base;
    shared_pages = pages;
    shared_adopted = true;
    epoch_advance();
    return true;
}

bool vm_shared_active(void) { return shared_pages != 0; }

void vm_shared_trim(void) {
    if (!shared_pages || shared_users) return;
    if (shared_adopted) {
        shared_adopted = false;
        shared_base = 0;
        shared_pages = 0;
        return;
    }
    for (unsigned i = 0; i < shared_pages; ++i) {
        user_alias(shared_base + (uintptr_t)i * PAGE_SIZE, false);
        if ((i & 15) == 15) kernel_io_wait();
    }
    if (!pages_free((void *)shared_base, shared_pages)) panic("shared block ownership corrupt");
    shared_base = 0;
    shared_pages = 0;
}

bool vm_create(struct vm_space *s) {
    *s = (struct vm_space){0};
    _Static_assert((USER_END - USER_BASE) >> 20 <= PAGE_SIZE / sizeof(pte_t),
                   "the tables' directory: a page");
    s->root = table_alloc(4);
    if (!s->root) return false;
    s->tables = table_alloc(1);
    if (!s->tables) {
        vm_cpu_free(s->root, 4);
        s->root = 0;
        return false;
    }
    memcpy(s->root, kernel_root, sizeof(kernel_root));
    return true;
}

static uint32_t *user_table(const struct vm_space *s, uint32_t address) {
    if (!s->root || address < USER_BASE || address >= USER_END) return 0;
    return (uint32_t *)(uintptr_t)s->tables[(address - USER_BASE) >> 20];
}

/* Links a megabyte's new table: zeroed before, as a mapping may add tables
 * while the process's other threads run (kernel/protection/process.c). PXN
 * prevents privileged instruction fetches from user mappings. */
static uint32_t *new_user_table(struct vm_space *s, uint32_t address) {
    uint32_t *table = table_alloc(1);
    if (!table) return 0;
    __asm__ volatile("dsb ishst" ::: "memory");
    s->tables[(address - USER_BASE) >> 20] = (uintptr_t)table;
    s->root[address >> 20] = (uintptr_t)table | 1 | 4;
    return table;
}

/* Section bits for permissions, as user_pte's for a page. */
static uint32_t section_bits(unsigned permissions) {
    uint32_t features;
    __asm__ volatile("mrc p15, 0, %0, c0, c1, 4" : "=r"(features)); /* ID_MMFR0 */
    return SECTION | SECTION_CACHED | SECTION_SHARED | ((features & 15) >= 4 ? SECTION_PXN : 0) |
           ((permissions & VM_WRITE) ? SECTION_USER_RW : SECTION_USER_RO) |
           ((permissions & VM_EXEC) ? 0 : SECTION_XN);
}

/* TLBIALLIS: every CPU's entries of any size, and its walk caches', after
 * the entries' stores. */
static void tlb_invalidate_all_cpus(void) {
    uint32_t zero = 0;
    __asm__ volatile("dsb ishst\n mcr p15, 0, %0, c8, c3, 0\n dsb ish\n isb"
                     :
                     : "r"(zero)
                     : "memory");
}

/* Changes a first-level entry that CPUs may have cached: break, every CPU's
 * invalidation, then make. A thread that touches the megabyte meanwhile
 * faults, and vm_fault has it wait for the space's lock, which the caller
 * holds unless the space is quiescent. */
static void root_replace(struct vm_space *s, uint32_t address, uint32_t descriptor) {
    uint32_t at = address & ~0xfffffu;
    s->root[at >> 20] = 0;
    tlb_invalidate_all_cpus();
    s->root[at >> 20] = descriptor;
    __asm__ volatile("dsb ishst" ::: "memory");
}

/* Whether a section stands for a private megabyte's table. */
static bool folded(const struct vm_space *s, uint32_t address) {
    return user_table(s, address) && (s->root[address >> 20] & 3) != TABLE;
}

/* Before any entry of a private section changes: the space is quiescent. */
static void unfold(struct vm_space *s, uint32_t address) {
    if (!folded(s, address)) return;
    root_replace(s, address, (uintptr_t)user_table(s, address) | 1 | 4);
    epoch_advance();
}

/* The section over a user address, or 0. */
static uint32_t user_section(const struct vm_space *s, uint32_t address) {
    if (!s->root || address < USER_BASE || address >= USER_END) return 0;
    uint32_t descriptor = s->root[address >> 20];
    return descriptor & SECTION ? descriptor : 0;
}

/* The table over address if it is empty, unlinked, for the caller to free;
 * or 0. */
static uint32_t *unlink_empty_table(struct vm_space *s, uint32_t address) {
    uint32_t *table = user_table(s, address);
    if (!table) return 0;
    for (unsigned i = 0; i < 256; ++i)
        if (table[i]) return 0;
    s->root[address >> 20] = 0;
    s->tables[(address - USER_BASE) >> 20] = 0;
    return table;
}

/* Frees the tables left empty over count pages from address. A CPU that
 * left the space keeps its walks through them (vm_leave) and could follow
 * one speculatively into whatever a freed page holds next, so they go back
 * only after every CPU's walk caches are invalidated, once a batch. */
static void release_empty_tables(struct vm_space *s, user_ptr address, unsigned count) {
    uint32_t *unlinked[32], last = (address + (count - 1) * PAGE_SIZE) & ~0xfffffu;
    unsigned n = 0;
    for (uint32_t at = address & ~0xfffffu;; at += 0x100000) {
        uint32_t *table = unlink_empty_table(s, at);
        if (table) unlinked[n++] = table;
        if (n && (n == 32 || at == last)) {
            tlb_invalidate_all_cpus();
            while (n) vm_cpu_free(unlinked[--n], 1);
        }
        if (at == last) break;
    }
}

/* On the service worker: a page of hundreds of megabytes frees for a second
 * or more, so the desktop runs every 16 pages, as in vm_shared_trim. */
void vm_destroy(struct vm_space *s) {
    if (s->root) {
        /* No CPU walks the space's root any more, but each may keep walks
         * through its tables (vm_leave): gone before any table is freed. */
        tlb_invalidate_all_cpus();
        unsigned freed = 0;
        for (uint32_t address = USER_BASE; address < USER_END; address += 0x100000) {
            uint32_t *table = user_table(s, address);
            if (!table) continue;
            /* A private section's hardware entry goes before its pages do. */
            s->root[address >> 20] = 0;
            for (unsigned i = 0; i < 256; ++i)
                /* Also the pages that an unmapping in progress holds. */
                if ((table[i] & SMALL) || table[i] >= PAGE_SIZE) {
                    uintptr_t address = table[i] & ~4095u;
                    bool device = device_entry(table[i]);
                    table[i] = 0;
                    if (!shared_page(address) && !device) free_user_page(address);
                    if ((++freed & 15) == 0) kernel_io_wait();
                }
            vm_cpu_free(table, 1);
        }
        vm_cpu_free(s->root, 4);
        vm_cpu_free(s->tables, 1);
        epoch_advance();
        if (s->shared) {
            if (!shared_users) panic("shared page block reference count");
            --shared_users;
            vm_shared_trim();
        }
    }
    *s = (struct vm_space){0};
}

/* A zeroed page for a private mapping, cached and clean to the point of
 * coherency, as code needs; or 0. */
static void *private_page(void) {
    void *page = pages_alloc(1, 1);
    if (page) user_alias((uintptr_t)page, true);
    return page;
}

bool vm_map(struct vm_space *s, user_ptr address, unsigned permissions) {
    if (!s->root || (address & (PAGE_SIZE - 1)) || address < USER_BASE || address >= USER_END ||
        s->mapped_pages >= USER_PAGE_QUOTA || (permissions & ~7u) ||
        (permissions && (!(permissions & VM_READ) || !user_permissions(permissions))))
        return false;
    uint32_t *table = user_table(s, address);
    if (!table) {
        if (user_section(s, address)) return false;
        table = new_user_table(s, address);
        if (!table) return false;
    }
    uint32_t *pte = &table[(address >> 12) & 255];
    if (*pte) return false;
    void *page = private_page();
    if (!page) {
        release_empty_tables(s, address, 1);
        return false;
    }
    *pte = user_pte((uintptr_t)page, permissions);
    ++s->mapped_pages;
    if (permissions & VM_EXEC) epoch_advance();
    return true;
}

unsigned vm_map_shared(struct vm_space *s, user_ptr address, unsigned page, unsigned count,
                       unsigned permissions) {
    if (!s->root || (address & (PAGE_SIZE - 1)) || address < USER_BASE || address >= USER_END ||
        !count || page >= shared_pages || count > shared_pages - page ||
        !(permissions & VM_READ) || (permissions & ~(VM_READ | VM_EXEC)))
        return 0;
    uintptr_t physical = shared_base + (uintptr_t)page * PAGE_SIZE;
    uint32_t *root = &s->root[address >> 20], mapped = 1;
    if (!*root && count >= SECTION_PAGES && !((address | physical) & 0xfffffu) &&
        USER_END - address >= 0x100000u) {
        __asm__ volatile("dsb ishst" ::: "memory");
        *root = physical | section_bits(permissions);
        mapped = SECTION_PAGES;
    } else {
        uint32_t *table = user_table(s, address);
        if (!table) {
            if (*root) return 0;
            table = new_user_table(s, address);
            if (!table) return 0;
        }
        uint32_t *pte = &table[(address >> 12) & 255];
        if (*pte) return 0;
        *pte = physical | SMALL | CACHED | SHARED | USER_RO | ((permissions & VM_EXEC) ? 0 : XN);
    }
    if (!s->shared) {
        s->shared = true;
        ++shared_users;
    }
    return mapped;
}

/* The permissions a present private entry gives the process. */
static unsigned entry_permissions(uint32_t pte) {
    if ((pte & (3 << 4)) == (1 << 4)) return 0;
    return VM_READ | ((pte & (1 << 9)) ? 0 : VM_WRITE) | ((pte & XN) ? 0 : VM_EXEC);
}

/* Every CPU's instruction cache and branch predictor (ICIALLUIS, BPIALLIS),
 * for a new executable page: lines of the page's last use may remain. */
static void instruction_sync_all(void) {
    __asm__ volatile("dsb ish\n mcr p15, 0, %0, c7, c1, 0\n mcr p15, 0, %0, c7, c1, 6\n"
                     "dsb ish\n isb"
                     :
                     : "r"(0)
                     : "memory");
}

/* Whether a megabyte awaits its first touch whole, with one set of
 * permissions the process has: then a section can stand for it. */
static bool whole_lazy(const uint32_t *table) {
    if (!lazy(table[0]) || !lazy_permissions(table[0])) return false;
    for (unsigned i = 1; i < SECTION_PAGES; ++i)
        if (table[i] != table[0]) return false;
    return true;
}

/* A megabyte's first touch: all of it, on one run of pages under a section,
 * if such a run is free and memory is not short. */
static bool commit_section(struct vm_space *s, uint32_t address) {
    uint32_t base = address & ~0xfffffu, *table = user_table(s, base);
    if (base < USER_HEAP_BASE || USER_HEAP_END - base < 0x100000u ||
        pages_available() < SECTION_PAGES + PAGES_SHORT ||
        s->mapped_pages + SECTION_PAGES + PAGES_SHORT > USER_PAGE_QUOTA || !whole_lazy(table))
        return false;
    uintptr_t run = (uintptr_t)pages_reserve_run(SECTION_PAGES);
    if (!run) return false;
    /* Zeroed and made cached outside the lock, as vm_fault's single page. */
    for (unsigned i = 0; i < SECTION_PAGES; ++i) {
        pages_zero((void *)(run + i * PAGE_SIZE));
        user_alias(run + i * PAGE_SIZE, true);
    }
    spin_lock(&s->lock);
    bool commit = whole_lazy(table) && s->mapped_pages + SECTION_PAGES <= USER_PAGE_QUOTA;
    unsigned permissions = lazy_permissions(table[0]);
    if (commit) {
        /* The table goes out of the walks before its entries turn valid, so
         * that no CPU sees both sizes. */
        root_replace(s, base, run | section_bits(permissions));
        for (unsigned i = 0; i < SECTION_PAGES; ++i)
            table[i] = user_pte(run + i * PAGE_SIZE, permissions);
        s->mapped_pages += SECTION_PAGES;
    }
    spin_unlock(&s->lock);
    if (!commit)
        for (unsigned i = 0; i < SECTION_PAGES; ++i) free_user_page(run + i * PAGE_SIZE);
    else if (permissions & VM_EXEC) instruction_sync_all();
    return commit;
}

bool vm_fault(struct vm_space *s, user_ptr address) {
    uint32_t *table = user_table(s, address);
    if (!table) return user_section(s, address) != 0;
    uint32_t *pte = &table[(address >> 12) & 255];
    /* Past any change another CPU is making to this megabyte. */
    spin_lock(&s->lock);
    spin_unlock(&s->lock);
    if (lazy(*pte) && !commit_section(s, address) && lazy(*pte)) {
        /* The page is made ready outside the lock, which then holds only
         * the entry's change; one that lost the race to another CPU goes
         * back. */
        void *page = private_page();
        if (!page) return false;
        spin_lock(&s->lock);
        uint32_t entry = *pte;
        bool commit = lazy(entry) && s->mapped_pages < USER_PAGE_QUOTA;
        if (commit) {
            *pte = user_pte((uintptr_t)page, lazy_permissions(entry));
            __asm__ volatile("dsb ishst" ::: "memory");
            ++s->mapped_pages;
        }
        spin_unlock(&s->lock);
        if (!commit) free_user_page((uintptr_t)page);
        else if (lazy_permissions(entry) & VM_EXEC) instruction_sync_all();
    }
    /* Present: also a megabyte that another CPU was turning into a section
     * when this one faulted on it; that CPU held the lock until it had. */
    spin_lock(&s->lock);
    bool present = (*pte & SMALL) != 0;
    spin_unlock(&s->lock);
    return present;
}

/* Whether a section without a table grants the permissions: such sections
 * hold the shared block alone, read-only. */
static bool section_allows(uint32_t section, unsigned permissions) {
    return section && !(permissions & VM_WRITE) &&
           (!(permissions & VM_EXEC) || !(section & SECTION_XN));
}

/* Whether a table's entry, mapped or lazy, grants the permissions. */
static bool entry_allows(uint32_t pte, unsigned permissions) {
    if (!(pte & SMALL) && !lazy(pte)) return false;
    unsigned granted = lazy(pte) ? lazy_permissions(pte) : entry_permissions(pte);
    return granted && (permissions & ~granted) == 0;
}

bool vm_allows(const struct vm_space *s, user_ptr address, unsigned permissions) {
    uint32_t *table = user_table(s, address);
    return table ? entry_allows(table[(address >> 12) & 255], permissions)
                 : section_allows(user_section(s, address), permissions);
}

/* vm_resolve through address's entry, *pte: first touch commits its page. */
static void *entry_resolve(const struct vm_space *s, uint32_t *pte, user_ptr address,
                           unsigned permissions) {
    if (!entry_allows(*pte, permissions)) return 0;
    if (lazy(*pte) && !vm_fault((struct vm_space *)s, address)) return 0;
    uint32_t entry = *pte;
    if (!(entry & SMALL)) return 0;
    return (void *)(uintptr_t)((entry & ~4095u) | (address & 4095));
}

void *vm_resolve(const struct vm_space *s, user_ptr address, unsigned permissions) {
    uint32_t *table = user_table(s, address);
    if (!table) {
        uint32_t section = user_section(s, address);
        if (!section_allows(section, permissions)) return 0;
        return (void *)(uintptr_t)((section & 0xfff00000u) | (address & 0xfffffu));
    }
    return entry_resolve(s, &table[(address >> 12) & 255], address, permissions);
}

bool vm_mapped(const struct vm_space *s, user_ptr address) {
    uint32_t *table = user_table(s, address);
    if (!table) return user_section(s, address) != 0;
    uint32_t pte = table[(address >> 12) & 255];
    return (pte & SMALL) || lazy(pte);
}

bool vm_protect(struct vm_space *s, user_ptr address, unsigned permissions) {
    if ((address & (PAGE_SIZE - 1)) || (permissions & ~7u) || !user_permissions(permissions) ||
        (permissions && !(permissions & VM_READ)))
        return false;
    uint32_t *table = user_table(s, address);
    if (!table) return false;
    uint32_t *pte = &table[(address >> 12) & 255];
    if (lazy(*pte)) {
        *pte = lazy_entry(permissions);
        return true;
    }
    if (!(*pte & SMALL) || shared_page(*pte & ~4095u) || device_entry(*pte)) return false;
    unfold(s, address);
    if (permissions & VM_EXEC) clean_user_page(*pte & ~4095u);
    *pte = user_pte(*pte & ~4095u, permissions);
    epoch_advance();
    return true;
}

bool vm_clear(struct vm_space *s, user_ptr address) {
    if (address & (PAGE_SIZE - 1)) return false;
    uint32_t *table = user_table(s, address);
    if (!table) return false;
    uint32_t *pte = &table[(address >> 12) & 255], entry = *pte;
    if (lazy(entry)) return true;
    uintptr_t physical = entry & ~4095u;
    if (!(entry & SMALL) || shared_page(physical) || device_entry(entry)) return false;
    if (folded(s, address)) {
        /* A section keeps its pages, and with them its one TLB entry for
         * the megabyte: zeroed in place. */
        memset((void *)physical, 0, PAGE_SIZE);
        if (!(entry & XN)) {
            clean_user_page(physical);
            epoch_advance();
        }
        return true;
    }
    /* The page goes back to the pool; the next touch commits a new one. */
    *pte = lazy_entry(entry_permissions(entry));
    free_user_page(physical);
    --s->mapped_pages;
    epoch_advance();
    return true;
}

bool vm_copy_from_user(const struct vm_space *s, void *out, user_ptr address, size_t size) {
    if (size && (size - 1 > UINT32_MAX - address)) return false;
    unsigned char *destination = out;
    while (size) {
        void *source = vm_resolve(s, address, VM_READ);
        if (!source) return false;
        size_t n = PAGE_SIZE - (address & (PAGE_SIZE - 1));
        if (n > size) n = size;
        memcpy(destination, source, n);
        destination += n;
        address += (uint32_t)n;
        size -= n;
    }
    return true;
}

/* Copies n bytes into one page of user memory that grants writing. A
 * private page stays while the process runs, but CPU 0 may take a device
 * mapping out (vm_unmap_device) or put one in where an entry is empty: such
 * an entry is read and written under the ranges lock, which vm_unmap_device
 * holds, so that no copy lands in a buffer given back. Without a table
 * there is only the shared block, which is read-only. */
static bool copy_to_page(const struct vm_space *s, user_ptr address, const void *data, size_t n) {
    uint32_t *table = user_table(s, address);
    if (!table) return false;
    uint32_t *pte = &table[(address >> 12) & 255], entry = *pte;
    if (entry && !device_entry(entry)) {
        void *destination = entry_resolve(s, pte, address, VM_WRITE);
        if (destination) memcpy(destination, data, n);
        return destination != 0;
    }
    struct spinlock *ranges = &((struct vm_space *)s)->ranges;
    spin_lock(ranges);
    entry = *pte;
    bool writable = device_entry(entry) && entry_allows(entry, VM_WRITE);
    if (writable) memcpy((void *)(uintptr_t)((entry & ~4095u) | (address & 4095)), data, n);
    spin_unlock(ranges);
    return writable;
}

bool vm_copy_to_user(const struct vm_space *s, user_ptr address, const void *data, size_t size) {
    /* Never partially deliver an event: a copy across pages checks them all
     * first, and fails part way only if a device mapping leaves meanwhile.
     * Within one page, as most are, one walk checks and finds it. */
    if (size && (address & (PAGE_SIZE - 1)) + size <= PAGE_SIZE)
        return copy_to_page(s, address, data, size);
    if (!vm_accessible(s, address, size, VM_WRITE)) return false;
    const unsigned char *source = data;
    while (size) {
        size_t n = PAGE_SIZE - (address & (PAGE_SIZE - 1));
        if (n > size) n = size;
        if (!copy_to_page(s, address, source, n)) return false;
        source += n;
        address += (uint32_t)n;
        size -= n;
    }
    return true;
}

bool vm_release(struct vm_space *s, user_ptr address, unsigned count) {
    if (!count || (address & (PAGE_SIZE - 1)) || address >= USER_END ||
        count > (USER_END - address) / PAGE_SIZE ||
        !allocation_range(address, address + count * PAGE_SIZE))
        return false;
    for (unsigned i = 0; i < count; ++i) {
        uint32_t at = address + i * PAGE_SIZE, *table = user_table(s, at);
        uint32_t pte = table ? table[(at >> 12) & 255] : 0;
        if (!lazy(pte) && (!(pte & SMALL) || shared_page(pte & ~4095u) || device_entry(pte)))
            return false;
    }
    for (unsigned i = 0; i < count; ++i) {
        uint32_t at = address + i * PAGE_SIZE;
        unfold(s, at);
        uint32_t *pte = &user_table(s, at)[(at >> 12) & 255], entry = *pte;
        *pte = 0;
        if (lazy(entry)) continue;
        free_user_page(entry & ~4095u);
        --s->mapped_pages;
    }
    release_empty_tables(s, address, count);
    epoch_advance(); /* The next entry to any space flushes the TLB. */
    return true;
}

/* Bytes from at to the end of its table's 1 MiB, or to end if that is nearer. */
static uint32_t table_stretch(uint32_t at, uint32_t end) {
    uint32_t stretch = 0x100000u - (at & 0xfffffu);
    return stretch < end - at ? stretch : end - at;
}

/* The first run of count free pages at a multiple of alignment pages in
 * [lower, upper), or 0. Lazy and retiring entries are not free. It goes
 * a table at a time, as a search without a hint (process.c) passes every
 * mapping of the heap: a page at a time, that took 1-3 ms on the Nexus 5. */
static user_ptr find_range(const struct vm_space *s, unsigned count, unsigned alignment,
                           user_ptr lower, user_ptr upper) {
    if (!allocation_range(lower, upper) || ((lower | upper) & (PAGE_SIZE - 1)) ||
        count > (upper - lower) / PAGE_SIZE || !alignment || (alignment & (alignment - 1)) ||
        alignment > (upper - lower) / PAGE_SIZE)
        return 0;
    if (!s->root || !count) return 0;
    uint32_t step = (uint32_t)alignment * PAGE_SIZE;
    uint32_t start = (lower + step - 1) & ~(step - 1);
    unsigned free_run = 0; /* Free pages from start to at */
    for (uint32_t at = start; at < upper;) {
        uint32_t stretch = table_stretch(at, upper);
        const uint32_t *table = user_table(s, at);
        if (!table) {
            if (count - free_run <= stretch / PAGE_SIZE) return start;
            free_run += stretch / PAGE_SIZE;
            at += stretch;
            continue;
        }
        const uint32_t *entry = &table[(at >> 12) & 255], *end = entry + stretch / PAGE_SIZE;
        while (entry < end) {
            if (!*entry) {
                ++entry;
                at += PAGE_SIZE;
                if (++free_run == count) return start;
                continue;
            }
            /* Past the mapped run; the next may start at a multiple of step. */
            do {
                ++entry;
                at += PAGE_SIZE;
            } while (entry < end && *entry);
            free_run = 0;
            start = (at + step - 1) & ~(step - 1);
            if (start < at) return 0;
            if (start != at) {
                at = start;
                break;
            }
        }
    }
    return 0;
}

bool vm_occupied(const struct vm_space *s, user_ptr address) {
    uint32_t *table = user_table(s, address);
    return table ? table[(address >> 12) & 255] != 0 : user_section(s, address) != 0;
}

/* The second-level tables count pages from address need, those missing
 * made. Tables a failure leaves empty stay: the process's other threads may
 * be running, and the kernel may be reading one on another CPU. */
static bool ensure_tables(struct vm_space *s, uint32_t address, unsigned count) {
    uint32_t end = address + count * PAGE_SIZE;
    for (uint32_t at = address; at < end; at += table_stretch(at, end))
        if (!user_table(s, at) && (user_section(s, at) || !new_user_table(s, at))) return false;
    return true;
}

bool vm_reserve(struct vm_space *s, user_ptr address, unsigned count, unsigned permissions) {
    if (!s->root || !count || (address & (PAGE_SIZE - 1)) || address < USER_BASE ||
        address >= USER_END || count > (USER_END - address) / PAGE_SIZE || (permissions & ~7u) ||
        (permissions && (!(permissions & VM_READ) || !user_permissions(permissions))))
        return false;
    uint32_t end = address + count * PAGE_SIZE;
    for (uint32_t at = address, n; at < end; at += n) {
        n = table_stretch(at, end);
        const uint32_t *table = user_table(s, at);
        if (table)
            for (unsigned i = 0; i < n / PAGE_SIZE; ++i)
                if (table[((at >> 12) & 255) + i]) return false;
    }
    if (!ensure_tables(s, address, count)) return false;
    for (uint32_t at = address, n; at < end; at += n) {
        n = table_stretch(at, end);
        uint32_t *entry = &user_table(s, at)[(at >> 12) & 255];
        spin_lock(&s->lock);
        for (unsigned i = 0; i < n / PAGE_SIZE; ++i) entry[i] = lazy_entry(permissions);
        spin_unlock(&s->lock);
    }
    return true;
}

user_ptr vm_reserve_range(struct vm_space *s, unsigned count, unsigned alignment, user_ptr lower,
                          user_ptr upper, unsigned permissions) {
    user_ptr start = find_range(s, count, alignment, lower, upper);
    return start && vm_reserve(s, start, count, permissions) ? start : 0;
}

user_ptr vm_map_device(struct vm_space *s, uintptr_t physical, unsigned count, uintptr_t guard) {
    if (!count || count >= (USER_HEAP_END - USER_HEAP_BASE) / PAGE_SIZE ||
        ((physical | guard) & (PAGE_SIZE - 1)))
        return 0;
    /* The process's threads may be mapping memory on other CPUs. */
    spin_lock(&s->ranges);
    user_ptr start = find_range(s, count + 1, 1, USER_HEAP_BASE, USER_HEAP_END);
    if (!start || !ensure_tables(s, start, count + 1)) {
        spin_unlock(&s->ranges);
        return 0;
    }
    /* Normal non-cacheable, as the GPU's SMMU maps them: no cache holds
     * them, so neither side needs maintenance, and no alias is cached. */
    for (unsigned i = 0; i <= count; ++i) {
        uint32_t at = start + i * PAGE_SIZE;
        user_table(s, at)[(at >> 12) & 255] =
            i < count ? (uint32_t)(physical + (uintptr_t)i * PAGE_SIZE) | SMALL | NORMAL | SHARED |
                            USER_RW | XN
                      : (uint32_t)guard | SMALL | NORMAL | SHARED | USER_RO | XN;
    }
    spin_unlock(&s->ranges);
    return start;
}

void vm_unmap_device(struct vm_space *s, user_ptr address, unsigned count) {
    spin_lock(&s->ranges);
    for (unsigned i = 0; i <= count; ++i) {
        uint32_t at = address + i * PAGE_SIZE, *table = user_table(s, at);
        if (!table || !device_entry(table[(at >> 12) & 255])) panic("device mapping corrupt");
        table[(at >> 12) & 255] = 0;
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
    spin_unlock(&s->ranges);
    epoch_advance();
}

bool vm_unmap_begin(struct vm_space *s, user_ptr address, unsigned count) {
    if (!count || (address & (PAGE_SIZE - 1)) || address >= USER_END ||
        count > (USER_END - address) / PAGE_SIZE ||
        !allocation_range(address, address + count * PAGE_SIZE))
        return false;
    uint32_t end = address + count * PAGE_SIZE;
    for (uint32_t at = address, n; at < end; at += n) {
        n = table_stretch(at, end);
        const uint32_t *table = user_table(s, at);
        if (!table) return false;
        for (unsigned i = 0; i < n / PAGE_SIZE; ++i) {
            uint32_t pte = table[((at >> 12) & 255) + i];
            if (!lazy(pte) && (!(pte & SMALL) || shared_page(pte & ~4095u) || device_entry(pte)))
                return false;
        }
    }
    for (uint32_t at = address, n; at < end; at += n) {
        n = table_stretch(at, end);
        unfold(s, at);
        uint32_t *entry = &user_table(s, at)[(at >> 12) & 255];
        for (unsigned i = 0; i < n / PAGE_SIZE; ++i)
            entry[i] = lazy(entry[i]) ? RETIRED : (entry[i] & ~4095u) | FREEING;
    }
    epoch_advance();
    return true;
}

void vm_unmap_page(struct vm_space *s, user_ptr address) {
    uint32_t *table = user_table(s, address);
    uint32_t *pte = table ? &table[(address >> 12) & 255] : 0;
    if (pte && *pte == RETIRED) return; /* It was lazy. */
    if (!pte || (*pte & 4095u) != FREEING) panic("retiring mapping corrupt");
    uintptr_t physical = *pte & ~4095u;
    /* The process's threads may be touching their first pages elsewhere. */
    spin_lock(&s->lock);
    *pte = RETIRED;
    --s->mapped_pages;
    spin_unlock(&s->lock);
    free_user_page(physical);
}

void vm_unmap_end(struct vm_space *s, user_ptr address, unsigned count) {
    uint32_t end = address + count * PAGE_SIZE;
    for (uint32_t at = address, n; at < end; at += n) {
        n = table_stretch(at, end);
        uint32_t *table = user_table(s, at);
        if (!table) panic("retired mapping corrupt");
        uint32_t *entry = &table[(at >> 12) & 255];
        for (unsigned i = 0; i < n / PAGE_SIZE; ++i) {
            if (entry[i] != RETIRED) panic("retired mapping corrupt");
            entry[i] = 0;
        }
    }
    release_empty_tables(s, address, count);
    epoch_advance(); /* The next entry to any space flushes the TLB. */
}
