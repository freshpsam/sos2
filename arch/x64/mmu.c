#include "vm.h"
#include "platform.h"
#include "kernel_io.h"
#include "boot_memory.h"
#include "runtime_files.h"
#include "machine.h"
#include "boot_progress.h"
#include "x86.h"

/* x64 4-level paging with 4 KiB pages, shaped like arch/arm64/mmu.c, and
 * x86's PAE paging, which the same code serves:
 * each address space has a PML4 whose entry 0 (the low 512 GiB) points to
 * its own PDPT, which plays arm64's level 1 root: entries 0-3 the shared
 * identity map of the kernel and RAM below 4 GiB (global, supervisor-only),
 * entries from USER_BASE its own user tables. PDPT, PD and PT entries cover
 * 1 GiB, 2 MiB and a page, as arm64's levels 1 to 3 do, so index_at is the
 * same. Devices may lie anywhere in the physical address space: those past
 * the first 512 GiB are mapped through PML4 entries of their own, which
 * every space shares. Every page is write-back, devices' MMIO uncached
 * (PAT's PCD|PWT) and a framebuffer write-combining (PWT alone): x86's DMA
 * is cache-coherent, so there are no uncached aliases, attribute changes or
 * cache maintenance. Writable memory is never executable outside
 * the JIT window, on CPUs with NX: x86 also runs on some without it
 * (x86_features.nx; copy.sh's v86), where bit 63 is reserved and nothing is
 * no-execute; SMEP keeps the kernel from running user pages, and the
 * kernel reaches user memory only through its own alias (vm_resolve), which
 * SMAP allows. The shared blocks are mapped with 2 MiB pages, as on arm64.
 * Kernel mappings never change after vm_init (but for the SMP
 * trampoline's page, on the boot CPU before the others start), so no TLB
 * shootdown is needed: user changes follow the mapping epoch, which makes
 * every CPU write CR3 before running a space again.
 * x86 (__i386__) keeps x64's PD and PT entries under a page-directory-pointer
 * table of four, one per GiB, which plays the PDPT. Entries 0 and 1 hold the
 * shared identity map of the kernel and RAM below 2 GiB, entry 3 the
 * devices' GiB: windows onto devices wherever they lie (window) and the
 * identity of its top 32 MiB; entry 2 the space's own user window
 * (include/user_abi.h), whose page directory is made with the space: the CPU
 * reads the four entries when CR3 is written, so they never change after.
 * boot.S's map covers all 4 GiB, which is all x86 reaches. Entries are 64
 * bits; x86 writes them with CMPXCHG8B, so that no walk sees half of one. */
#define PRESENT     (1ull << 0)
#define WRITABLE    (1ull << 1)
#define USER        (1ull << 2)
#define UNCACHED    (3ull << 3) /* PCD | PWT */
#define COMBINING   (1ull << 3) /* PWT: PAT entry 1, write-combining (cpu.c) */
#define ACCESSED    (1ull << 5)
#define DIRTY       (1ull << 6)
#define LARGE       (1ull << 7) /* a 2 MiB page, in a PD entry */
#define GLOBAL      (1ull << 8)
#define DEVICE      (1ull << 9) /* GPU buffer page (vm_map_device_pages), not owned by space */
#define NX          (x86_features.nx ? 1ull << 63 : 0)
#define ADDRESS     0x000ffffffffff000ull
#define TABLE       (PRESENT | WRITABLE)
#define USER_TABLE  (PRESENT | WRITABLE | USER)
#define KERNEL_RO   NX
#define KERNEL_RX   0ull
#define KERNEL_RW   (WRITABLE | NX)
#define BLOCK_PAGES 512
#define ENTRIES     512
#define L3_SPAN     0x200000ull /* bytes one page table maps */
#define GIB         0x40000000ull
/* Entries without PRESENT, which the CPU ignores (include/vm.h), as arm64's
 * invalid ones: LAZY awaits its first touch, with the permissions its page
 * will have from LAZY_SHIFT up; of a range being unmapped, FREEING holds the
 * page its retired translation mapped and RETIRED held one freed since, or
 * was lazy. */
#define LAZY       (1ull << 2)
#define FREEING    (1ull << 3)
#define RETIRED    (LAZY | FREEING)
#define LAZY_SHIFT 4
#ifdef __i386__
_Static_assert(USER_BASE == 2 * GIB && USER_END == 3 * GIB,
               "user window: the third page-directory-pointer entry");
#define USER_SLOT 2
/* The devices' windows in the devices' GiB, below its top 32 MiB, which
 * stay identity (see machine_early_map). */
#define WINDOWS_BASE 0xc0000000u
#define WINDOWS_END  0xfe000000u

/* The kernel's own space: its pointer table (32-byte aligned, below 4 GiB, as
 * PAE wants it) and the page directories of the RAM below 2 GiB and of the
 * devices' GiB, which every space shares. */
static pte_t kernel_root[4] __attribute__((aligned(32)));
static pte_t kernel_directories[3][ENTRIES] __attribute__((aligned(4096)));
static struct vm_space kernel_space = {.root = kernel_root};
#else
_Static_assert(USER_BASE % GIB == 0 && USER_END % GIB == 0 && USER_END <= (1ull << 39),
               "user window: whole PDPT entries inside the PML4's first");

static pte_t kernel_pml4[ENTRIES] __attribute__((aligned(4096)));
static pte_t kernel_root[ENTRIES] __attribute__((aligned(4096)));
static struct vm_space kernel_space = {.root = kernel_pml4};
#endif
extern char __image_start[], __image_end[], __text_end[], __rodata_end[], __stack_guard[];

static unsigned index_at(uint64_t address, unsigned level) {
    return (unsigned)(address >> (39 - 9 * level)) & (ENTRIES - 1);
}

/* An entry, read or written whole. On 32-bit PAE x86 a plain 64-bit load can
 * tear between the low physical/present bits and the high NX bit. */
static pte_t load(const pte_t *entry) {
#ifdef __i386__
    uint32_t low = 0, high = 0;
    __asm__ volatile("lock cmpxchg8b %0"
                     : "+m"(*(pte_t *)entry), "+a"(low), "+d"(high)
                     : "b"(0u), "c"(0u)
                     : "memory", "cc");
    return (uint64_t)high << 32 | low;
#else
    return __atomic_load_n(entry, __ATOMIC_ACQUIRE);
#endif
}

static void store(pte_t *entry, pte_t value) {
#ifdef __i386__
    uint32_t low = (uint32_t)*entry, high = (uint32_t)(*entry >> 32);
    __asm__ volatile("1: lock cmpxchg8b %0\n jnz 1b"
                     : "+m"(*entry), "+a"(low), "+d"(high)
                     : "b"((uint32_t)value), "c"((uint32_t)(value >> 32))
                     : "memory", "cc");
#else
    __atomic_store_n(entry, value, __ATOMIC_RELEASE);
#endif
}

/* The next-level table an entry points to, allocated (zeroed) if absent and
 * wanted. */
static pte_t *next_table(pte_t *entry, bool allocate, pte_t flags) {
    pte_t value = load(entry);
    if (!(value & PRESENT)) {
        if (!allocate || value) return 0;
        pte_t *table = pages_alloc(1, 1);
        if (!table) return 0;
        /* Zeroed before it is linked: a mapping may add tables while the
         * process's other threads run (kernel/protection/process.c). */
        value = (uintptr_t)table | flags;
        store(entry, value);
    }
    if (value & LARGE) return 0; /* A 2 MiB page has no table. */
    return (pte_t *)(uintptr_t)(value & ADDRESS);
}

/* The page directory over an address under a root, made when wanted: x64's
 * under a PDPT; x86's pointer table holds its four, made with it. */
static pte_t *directory(pte_t *root, uint64_t address, bool allocate, pte_t flags) {
#ifdef __i386__
    (void)allocate;
    (void)flags;
    pte_t entry = load(&root[address >> 30]);
    return entry & PRESENT ? (pte_t *)(uintptr_t)(entry & ADDRESS) : 0;
#else
    return next_table(&root[index_at(address, 1)], allocate, flags);
#endif
}

/* The page table that maps address under a root. */
static pte_t *leaf_table(pte_t *root, uint64_t address, bool allocate, pte_t flags) {
    pte_t *level2 = directory(root, address, allocate, flags);
    return level2 ? next_table(&level2[index_at(address, 2)], allocate, flags) : 0;
}

/* The root a space's user tables hang from: x64's PDPT, PML4 entry 0's
 * table; x86's pointer table itself. */
static pte_t *user_root(const struct vm_space *s) {
#ifdef __i386__
    return s->root;
#else
    return (pte_t *)(uintptr_t)(load(&s->root[0]) & ADDRESS);
#endif
}

/* The kernel's root for an address: x64's kernel_root for the first 512 GiB,
 * which each space copies, else a shared PDPT under its own PML4 entry. */
static pte_t *kernel_pdpt(uint64_t address) {
#ifdef __i386__
    (void)address;
    return kernel_root;
#else
    unsigned top = (unsigned)(address >> 39) & (ENTRIES - 1);
    return top ? next_table(&kernel_pml4[top], true, TABLE) : kernel_root;
#endif
}

static bool overlap(uint64_t start, uint64_t end, uint64_t other_start, uint64_t other_end) {
    return start < other_end && other_start < end;
}

static bool kernel_map(uint64_t start, uint64_t size, pte_t flags) {
#ifdef __i386__
    /* x86's 4 GiB, but for the user window and the devices' windows. */
    if (!size || start >= (1ull << 32) || size > (1ull << 32) - start ||
        overlap(start, start + size, USER_BASE, USER_END) ||
        overlap(start, start + size, WINDOWS_BASE, WINDOWS_END))
        return false;
#else
    if (!size || start >= (1ull << 47) || size > (1ull << 47) - start)
        return false;
#endif
    uint64_t last = (start + size - 1) & ~(uint64_t)(PAGE_SIZE - 1);
    for (uint64_t p = start & ~(uint64_t)(PAGE_SIZE - 1);; p += PAGE_SIZE) {
        pte_t *root = kernel_pdpt(p);
        pte_t *table = root ? leaf_table(root, p, true, TABLE) : 0;
        if (!table) return false;
        store(&table[index_at(p, 3)], p | PRESENT | ACCESSED | DIRTY | GLOBAL | flags);
        if (!(p & 0xfffff)) boot_progress_poll();
        if (p == last) return true;
    }
}

static void kernel_unmap(uintptr_t address) {
    pte_t *table = leaf_table(kernel_root, address, true, TABLE);
    if (!table) panic("kernel page table allocation failed");
    store(&table[index_at(address, 3)], 0);
}

void *vm_cpu_alloc(unsigned count) { return pages_alloc(count, 1); }

void vm_cpu_free(void *buffer, unsigned count) {
    if (!pages_free(buffer, count)) panic("CPU buffer ownership corrupt");
}

static void free_user_page(uintptr_t address) {
    if (!pages_free((void *)address, 1)) panic("user page ownership corrupt");
}

static bool lazy(pte_t entry) { return (entry & (PRESENT | RETIRED)) == LAZY; }

static bool device_entry(pte_t entry) { return (entry & (PRESENT | DEVICE)) == (PRESENT | DEVICE); }

static pte_t lazy_entry(unsigned permissions) { return LAZY | (pte_t)permissions << LAZY_SHIFT; }

static unsigned lazy_permissions(pte_t entry) { return (unsigned)(entry >> LAZY_SHIFT) & 7; }

/* Mapping epoch, as in arch/arm32/mmu.c: advanced (by the boot CPU, while that
 * space is quiescent) whenever a user mapping is removed, downgraded or made
 * executable, user code changes, or an address space is destroyed. A word,
 * which x86 too reads and writes whole: on 32 bits it would take years of
 * changes to wrap back to a value a CPU last saw. */
static uintptr_t epoch;

static void epoch_advance(void) {
    __atomic_store_n(&epoch, __atomic_load_n(&epoch, __ATOMIC_RELAXED) + 1, __ATOMIC_RELEASE);
}

uint64_t vm_epoch(void) { return __atomic_load_n(&epoch, __ATOMIC_ACQUIRE); }

static void load_root(const pte_t *root) {
    __asm__ volatile("mov %0, %%cr3" : : "r"((uintptr_t)root) : "memory");
}

/* Writing CR3 drops every non-global translation (and on x86 reloads the
 * pointer table), so entering a space always starts from its tables; the
 * kernel's own are global and stay. */
void vm_enter(const struct vm_space *space, bool flush) {
    (void)flush;
    load_root(space->root);
}

void vm_leave(void) { load_root(kernel_space.root); }

bool vm_secondary_init(void) { return true; } /* The trampoline loaded the kernel's root. */

uintptr_t x86_kernel_root(void) { return (uintptr_t)kernel_space.root; }

void x86_trampoline_page(bool writable) {
    pte_t *table = leaf_table(kernel_root, X86_TRAMPOLINE, true, TABLE);
    if (!table) panic("trampoline page table allocation failed");
    store(&table[index_at(X86_TRAMPOLINE, 3)], X86_TRAMPOLINE | PRESENT | ACCESSED | DIRTY |
                                                   GLOBAL | (writable ? KERNEL_RW : KERNEL_RX));
    __asm__ volatile("invlpg (%0)" : : "r"((uintptr_t)X86_TRAMPOLINE) : "memory");
}

#ifdef __i386__
/* Devices' windows. x86 reaches 4 GiB, of which the user window takes the
 * third, and a PC's devices may lie anywhere: in that GiB, past 4 GiB
 * (64-bit BARs) or below 2 GiB on a PC with little RAM. So each device but
 * those in the top 32 MiB, which stay identity (the local APIC and the
 * IOAPICs), gets a window of whole 2 MiB
 * pages in the devices' GiB, taken downwards from those 32 MiB: written
 * into boot.S's map at once, which makes it reachable from then on, and
 * into the kernel's by vm_init. A window serves every later request inside
 * it with its caching. ACPI's tables, which machine.c reads through boot.S's
 * identity map after the first window (the framebuffer's), lie lower, in
 * RAM. */
extern pte_t boot_pd[4 * ENTRIES];

struct window {
    uint64_t physical;
    uint32_t start, size;
    pte_t caching;
};
static struct window windows[24];
static unsigned window_count;
static uint32_t windows_low = WINDOWS_END;
static bool windows_closed; /* vm_init has mapped them: no more */

uintptr_t machine_early_map(uint64_t start, uint64_t size, bool write_combining) {
    pte_t caching = write_combining ? COMBINING : UNCACHED;
    if (!size || start > (ADDRESS | 0xfff) || size - 1 > (ADDRESS | 0xfff) - start) return 0;
    if (start >= WINDOWS_END && start + size <= (1ull << 32)) return (uintptr_t)start;
    for (unsigned i = 0; i < window_count; ++i)
        if (windows[i].caching == caching && start >= windows[i].physical &&
            start - windows[i].physical + size <= windows[i].size)
            return windows[i].start + (uintptr_t)(start - windows[i].physical);
    uint64_t first = start & ~(L3_SPAN - 1), end = (start + size + L3_SPAN - 1) & ~(L3_SPAN - 1);
    if (windows_closed || window_count == sizeof(windows) / sizeof(windows[0]) ||
        end - first > windows_low - WINDOWS_BASE)
        return 0;
    uint32_t at = windows_low - (uint32_t)(end - first);
    for (uint64_t p = first; p < end; p += L3_SPAN) {
        uint32_t v = at + (uint32_t)(p - first);
        store(&boot_pd[v / L3_SPAN], p | PRESENT | LARGE | ACCESSED | DIRTY | KERNEL_RW | caching);
        __asm__ volatile("invlpg (%0)" : : "r"(v) : "memory");
    }
    windows[window_count++] = (struct window){first, at, (uint32_t)(end - first), caching};
    windows_low = at;
    return at + (uintptr_t)(start - first);
}
#else
/* boot.S's tables, which carry the kernel until vm_init, and the few more
 * that what lies past their low 4 GiB needs before then: devices' windows,
 * a framebuffer and a page pool, whose first tables vm_init writes there. */
extern pte_t boot_pml4[ENTRIES];
static pte_t boot_tables[16][ENTRIES] __attribute__((aligned(4096)));
static unsigned boot_tables_used;

static pte_t *boot_table(pte_t *entry) {
    if (!(*entry & PRESENT)) {
        if (boot_tables_used == sizeof(boot_tables) / sizeof(boot_tables[0])) return 0;
        *entry = (uintptr_t)boot_tables[boot_tables_used++] | TABLE;
    }
    return *entry & LARGE ? 0 : (pte_t *)(uintptr_t)(*entry & ADDRESS);
}

/* 2 MiB pages from start's to the one holding its last byte, all past
 * the boot map's 4 GiB (whose own pages would need flushing). */
static bool early_map(uint64_t start, uint64_t size, pte_t attributes) {
    if (!size || start < (1ull << 32) || start >= (1ull << 47) || size > (1ull << 47) - start)
        return false;
    for (uint64_t at = start & ~(L3_SPAN - 1); at < start + size; at += L3_SPAN) {
        pte_t *pdpt = boot_table(&boot_pml4[(at >> 39) & (ENTRIES - 1)]);
        pte_t *pd = pdpt ? boot_table(&pdpt[index_at(at, 1)]) : 0;
        if (!pd) return false;
        pd[index_at(at, 2)] = at | PRESENT | WRITABLE | LARGE | attributes;
    }
    return true;
}

uintptr_t machine_early_map(uint64_t start, uint64_t size, bool write_combining) {
    if (!size || start > UINT64_MAX - size) return 0;
    uint64_t end = start + size, first = start < (1ull << 32) ? 1ull << 32 : start;
    if (end > first && !early_map(first, end - first, write_combining ? COMBINING : UNCACHED)) return 0;
    return (uintptr_t)start;
}
#endif

/* Whether RAM from lower to upper may be the kernel's: not the user window
 * and, on x86, below it, where its map has room for RAM. */
static bool kernel_ram(uint64_t lower, uint64_t upper) {
#ifdef __i386__
    (void)lower;
    return upper <= USER_BASE;
#else
    return !overlap(lower, upper, USER_BASE, USER_END);
#endif
}

bool vm_init(const struct platform_devices *d, uintptr_t dtb) {
    const struct machine *machine = machine_get();
    uintptr_t start = (uintptr_t)__image_start, end = (uintptr_t)__image_end;
    uintptr_t resources = runtime_files_base();
    uint32_t resource_size = runtime_files_size();
    /* The page pool is every large free stretch of RAM the memory map
     * reports (on x86, below the user window), the reservations between them
     * withheld. */
    struct memory_region pool[BOOT_POOL_REGIONS];
    unsigned regions = boot_memory_pool(d, dtb, start, end, resources, resource_size,
                                        (uint64_t)PAGE_POOL_PAGES * PAGE_SIZE, pool);
    if (!regions || end <= start || !fdt_range_in_ram(d, start, end - start) ||
        !kernel_ram(start, end))
        return false;
    if (resource_size && (overlap(resources, (uint64_t)resources + resource_size, start, end) ||
                          !kernel_ram(resources, (uint64_t)resources + resource_size)))
        return false;
    for (size_t i = 0; i < d->reserved_region_count; ++i) {
        const struct memory_region *r = &d->reserved_regions[i];
        if (r->size > UINT64_MAX - r->start || overlap(start, end, r->start, r->start + r->size))
            return false;
    }
    uint64_t total = 0;
    for (unsigned n = 0; n < regions; ++n) {
        uint64_t lower = pool[n].start, upper = lower + pool[n].size;
        if ((lower | upper) & (PAGE_SIZE - 1) || upper <= lower ||
            (n && lower < pool[n - 1].start + pool[n - 1].size) ||
            !fdt_range_in_ram(d, lower, upper - lower) || !kernel_ram(lower, upper) ||
            overlap(lower, upper, start, end) ||
            (resource_size &&
             overlap(lower, upper, resources, (uint64_t)resources + resource_size)))
            return false;
        for (size_t i = 0; i < d->reserved_region_count; ++i) {
            const struct memory_region *r = &d->reserved_regions[i];
            if (overlap(lower, upper, r->start, r->start + r->size)) return false;
        }
        for (unsigned i = 0; i < machine->device_count; ++i) {
            const struct machine_mapping *r = &machine->devices[i];
            if (overlap(lower, upper, r->start, (uint64_t)r->start + r->size)) return false;
        }
        total += upper - lower;
    }
#ifndef __i386__
    /* A pool past the boot map (a PC's RAM mostly lies above 4 GiB) on
     * whole 2 MiB pages, which boot.S's tables then reach: kernel_map
     * writes the first of the kernel's tables there. A stretch above 4 GiB
     * holding no whole 2 MiB page is left out. */
    for (unsigned n = 0; n < regions;) {
        uint64_t lower = pool[n].start, upper = lower + pool[n].size;
        if (upper > (1ull << 32)) {
            uint64_t high = lower < (1ull << 32) ? 1ull << 32 : (lower + L3_SPAN - 1) & ~(L3_SPAN - 1);
            uint64_t top = upper & ~(L3_SPAN - 1);
            if (lower >= (1ull << 32)) lower = high;
            upper = top > high ? top : high;
            if (top > high && !early_map(high, top - high, 0)) return false;
        }
        total -= pool[n].size - (upper > lower ? upper - lower : 0);
        if (upper <= lower) {
            for (unsigned i = n; i + 1 < regions; ++i) pool[i] = pool[i + 1];
            --regions;
            continue;
        }
        pool[n++] = (struct memory_region){lower, upper - lower};
    }
    if (!regions) return false;
#endif
    uintptr_t pool_start = (uintptr_t)pool[0].start;
    uintptr_t pool_end = (uintptr_t)(pool[regions - 1].start + pool[regions - 1].size);
    if (total < (256u << 20) || !pages_init((void *)pool_start, pool_end - pool_start))
        return false;
    for (unsigned n = 1; n < regions; ++n) {
        uintptr_t gap = (uintptr_t)(pool[n - 1].start + pool[n - 1].size);
        if (pool[n].start > gap && !pages_withhold((void *)gap, (uintptr_t)pool[n].start - gap))
            return false;
    }
    memset(kernel_root, 0, sizeof(kernel_root));
#ifdef __i386__
    memset(kernel_directories, 0, sizeof(kernel_directories));
    for (unsigned i = 0; i < 4; ++i)
        if (i != USER_SLOT)
            kernel_root[i] = (uintptr_t)kernel_directories[i < USER_SLOT ? i : 2] | PRESENT;
    /* The devices' windows, as boot.S's map has them; no more open after. */
    windows_closed = true;
    for (uint32_t v = windows_low; v < WINDOWS_END; v += L3_SPAN)
        kernel_directories[2][index_at(v, 2)] = boot_pd[v / L3_SPAN] | GLOBAL;
#else
    memset(kernel_pml4, 0, sizeof(kernel_pml4));
    kernel_pml4[0] = (uintptr_t)kernel_root | TABLE;
#endif
    if (!kernel_map(start, (uintptr_t)__text_end - start, KERNEL_RX) ||
        !kernel_map((uintptr_t)__text_end, (uintptr_t)(__rodata_end - __text_end), KERNEL_RO) ||
        !kernel_map((uintptr_t)__rodata_end, (uintptr_t)(__image_end - __rodata_end), KERNEL_RW))
        return false;
    for (unsigned n = 0; n < regions; ++n)
        if (!kernel_map(pool[n].start, pool[n].size, KERNEL_RW)) return false;
    if (resource_size && !kernel_map(resources, resource_size, KERNEL_RO)) return false;
    for (unsigned i = 0; i < machine->device_count; ++i) {
        const struct machine_mapping *r = &machine->devices[i];
#ifdef __i386__
        if (overlap(r->start, (uint64_t)r->start + r->size, WINDOWS_BASE, WINDOWS_END))
            continue; /* mapped with its window */
#endif
        if (overlap(r->start, (uint64_t)r->start + r->size, USER_BASE, USER_END) ||
            !kernel_map(r->start, r->size, (r->write_combining ? COMBINING : UNCACHED) | KERNEL_RW))
            return false;
    }
    kernel_unmap((uintptr_t)__stack_guard);
    kernel_unmap((uintptr_t)kernel_io_stack);
    for (unsigned cpu = 1; cpu < CPU_MAX; ++cpu) kernel_unmap((uintptr_t)cpu_stacks[cpu - 1]);
    for (unsigned cpu = 0; cpu < CPU_MAX; ++cpu) {
        kernel_unmap((uintptr_t)x86_exception_stacks[cpu]);
        kernel_unmap((uintptr_t)x86_fatal_stacks[cpu]);
    }
    load_root(kernel_space.root);
    return true;
}

/* The shared blocks' side here (include/vm.h): their pages need nothing,
 * and code changes reach instruction fetch by themselves on x86; the epoch
 * has every CPU enter its space afresh. */
const unsigned vm_large_pages = BLOCK_PAGES;

void vm_arch_shared_own(uintptr_t base, unsigned pages, bool owned) {
    (void)base, (void)pages, (void)owned;
}

void vm_arch_shared_publish(uintptr_t base, unsigned pages) {
    (void)base, (void)pages;
    epoch_advance();
}

/* A space's root, and its user tables' root: x64's PML4 and PDPT, whose
 * first GiBs the kernel's map; x86's pointer table and its user directory. */
bool vm_create(struct vm_space *s) {
    *s = (struct vm_space){0};
    pte_t *root = pages_alloc(1, 1), *table = root ? pages_alloc(1, 1) : 0;
    if (!table) {
        if (root) vm_cpu_free(root, 1);
        return false;
    }
#ifdef __i386__
    memcpy(root, kernel_root, sizeof(kernel_root));
    root[USER_SLOT] = (uintptr_t)table | PRESENT;
#else
    memcpy(table, kernel_root, sizeof(kernel_root));
    root[0] = (uintptr_t)table | USER_TABLE;
    memcpy(root + 1, kernel_pml4 + 1, (ENTRIES - 1) * sizeof(pte_t));
#endif
    s->root = root;
    return true;
}

/* The page table holding a user address's entry, if present. */
static pte_t *user_table(const struct vm_space *s, user_ptr address) {
    if (!s->root || address < USER_BASE || address >= USER_END) return 0;
    return leaf_table(user_root(s), address, false, 0);
}

/* The 2 MiB page over a user address, or 0. */
static pte_t user_block(const struct vm_space *s, user_ptr address) {
    if (!s->root || address < USER_BASE || address >= USER_END) return 0;
    pte_t *level2 = directory(user_root(s), address, false, 0);
    pte_t entry = level2 ? load(&level2[index_at(address, 2)]) : 0;
    return (entry & (PRESENT | LARGE)) == (PRESENT | LARGE) ? entry : 0;
}

static pte_t *new_user_table(struct vm_space *s, user_ptr address) {
    return leaf_table(user_root(s), address, true, USER_TABLE);
}

static void release_empty_table(struct vm_space *s, user_ptr address) {
    pte_t *level2 = directory(user_root(s), address, false, 0);
    pte_t *table = user_table(s, address);
    if (!level2 || !table) return;
    for (unsigned i = 0; i < ENTRIES; ++i)
        if (table[i]) return;
    store(&level2[index_at(address, 2)], 0);
    vm_cpu_free(table, 1);
}

/* Frees the tables left empty over count pages from address. */
static void release_empty_tables(struct vm_space *s, user_ptr address, unsigned count) {
    user_ptr last = (address + (user_ptr)(count - 1) * PAGE_SIZE) & ~(L3_SPAN - 1);
    for (user_ptr at = address & ~(L3_SPAN - 1);; at += L3_SPAN) {
        release_empty_table(s, at);
        if (at == last) break;
    }
}

/* On the service worker: a page of a gigabyte frees for a second or more, so
 * the desktop runs every 16 pages, as in vm_shared_trim. */
void vm_destroy(struct vm_space *s) {
    if (s->root) {
        pte_t *root = user_root(s);
        unsigned freed = 0;
        for (uint64_t at = USER_BASE; at < USER_END; at += GIB) {
            pte_t *level2 = directory(root, at, false, 0);
            if (!level2) continue;
            for (unsigned j = 0; j < ENTRIES; ++j) {
                if ((level2[j] & (PRESENT | LARGE)) == (PRESENT | LARGE)) {
                    level2[j] = 0; /* a shared block's: not owned */
                    continue;
                }
                pte_t *table = next_table(&level2[j], false, 0);
                if (!table) continue;
                for (unsigned k = 0; k < ENTRIES; ++k)
                    if ((table[k] & PRESENT) || (table[k] & ~ADDRESS) == FREEING) {
                        pte_t entry = table[k];
                        uintptr_t physical = (uintptr_t)(entry & ADDRESS);
                        table[k] = 0;
                        if (!device_entry(entry) && !vm_shared_page(physical))
                            free_user_page(physical);
                        if ((++freed & 15) == 0) kernel_io_wait();
                    }
                vm_cpu_free(table, 1);
            }
            vm_cpu_free(level2, 1);
        }
#ifndef __i386__
        vm_cpu_free(root, 1);
#endif
        vm_cpu_free(s->root, 1);
        epoch_advance();
        vm_shared_release(s);
    }
    *s = (struct vm_space){0};
}

/* Writable and executable at once only in the JIT window, which x86 leaves
 * empty (include/user_abi.h); the kernel lets only web page processes map it
 * (kernel/protection/process.c). */
static bool user_permissions(user_ptr address, unsigned permissions) {
    return (permissions & VM_READ) && !(permissions & ~7u) &&
           ((permissions & (VM_WRITE | VM_EXEC)) != (VM_WRITE | VM_EXEC) ||
            (address >= USER_JIT_BASE && address < USER_JIT_END));
}

/* A page's entry. No permissions make it kernel-only: mapped and counted, but
 * inaccessible to the process. */
static pte_t user_entry(uintptr_t physical, unsigned permissions) {
    pte_t entry = physical | PRESENT | ACCESSED | DIRTY;
    if (!permissions) return entry | KERNEL_RW;
    return entry | USER | ((permissions & VM_WRITE) ? WRITABLE : 0) |
           ((permissions & VM_EXEC) ? 0 : NX);
}

bool vm_map(struct vm_space *s, user_ptr address, unsigned permissions) {
    if (!s->root || (address & (PAGE_SIZE - 1)) || address < USER_BASE || address >= USER_END ||
        s->mapped_pages >= USER_MEMORY_QUOTA ||
        (permissions && !user_permissions(address, permissions)))
        return false;
    pte_t *table = new_user_table(s, address);
    if (!table) return false;
    pte_t *pte = &table[index_at(address, 3)];
    if (*pte) return false;
    void *page = pages_alloc(1, 1);
    if (!page) {
        release_empty_table(s, address);
        return false;
    }
    store(pte, user_entry((uintptr_t)page, permissions));
    ++s->mapped_pages;
    if (permissions & VM_EXEC) epoch_advance();
    return true;
}

unsigned vm_map_shared(struct vm_space *s, unsigned block, user_ptr address, unsigned page,
                       unsigned count, unsigned permissions) {
    uintptr_t physical;
    if (!s->root || (address & (PAGE_SIZE - 1)) || address < USER_BASE || address >= USER_END ||
        !vm_shared_range(block, page, count, &physical) || !(permissions & VM_READ) ||
        (permissions & ~(VM_READ | VM_EXEC)))
        return 0;
    pte_t entry = user_entry(physical, permissions);
    unsigned mapped = 1;
    pte_t *level2 = directory(user_root(s), address, true, USER_TABLE);
    if (!level2) return 0;
    pte_t *slot = &level2[index_at(address, 2)];
    if (!*slot && count >= BLOCK_PAGES && !((address | physical) & (L3_SPAN - 1))) {
        store(slot, entry | LARGE);
        mapped = BLOCK_PAGES;
    } else {
        pte_t *table = next_table(slot, true, USER_TABLE);
        if (!table || table[index_at(address, 3)]) return 0;
        store(&table[index_at(address, 3)], entry);
    }
    vm_shared_use(s, block);
    return mapped;
}

/* The permissions a present entry was given; without NX none is known to be
 * executable, and none needs to be. */
static unsigned entry_permissions(pte_t pte) {
    if (!(pte & USER)) return 0;
    unsigned exec = NX ? ((pte & NX) ? 0 : VM_EXEC) : ((pte & WRITABLE) ? 0 : VM_EXEC);
    return VM_READ | ((pte & WRITABLE) ? VM_WRITE : 0) | exec;
}

bool vm_fault(struct vm_space *s, user_ptr address) {
    pte_t *table = user_table(s, address);
    if (!table) return user_block(s, address) != 0;
    pte_t *pte = &table[index_at(address, 3)];
    pte_t initial = load(pte);
    if (initial & PRESENT) return true;
    if (!lazy(initial) || !lazy_permissions(initial)) return false;
    /* The page is zeroed outside the lock, which then holds only the
     * entry's change; one that lost the race to another CPU goes back. */
    void *page = pages_alloc(1, 1);
    if (!page) return false;
    spin_lock(&s->lock);
    pte_t entry = load(pte);
    bool commit = lazy(entry) && lazy_permissions(entry) && s->mapped_pages < USER_MEMORY_QUOTA;
    if (commit) {
        store(pte, user_entry((uintptr_t)page, lazy_permissions(entry)));
        ++s->mapped_pages;
    }
    bool present = (load(pte) & PRESENT) != 0;
    spin_unlock(&s->lock);
    if (!commit) free_user_page((uintptr_t)page);
    return present;
}

/* The entry of a user address and what it covers, for the checks below: a
 * page's, or a 2 MiB page's. */
static pte_t user_entry_at(const struct vm_space *s, user_ptr address, uintptr_t *span) {
    pte_t *table = user_table(s, address);
    *span = table ? PAGE_SIZE : L3_SPAN;
    if (!table) return user_block(s, address);
    pte_t pte = load(&table[index_at(address, 3)]);
    return (pte & PRESENT) || lazy(pte) ? pte : 0;
}

/* Whether a user entry, mapped or lazy, grants the permissions. */
static bool entry_allows(pte_t pte, unsigned permissions) {
    if (!pte) return false;
    if (lazy(pte)) {
        unsigned granted = lazy_permissions(pte);
        return granted && (permissions & ~granted) == 0;
    }
    /* Without NX every page a process reads is executable to it. */
    return (pte & USER) && (!(permissions & VM_WRITE) || (pte & WRITABLE)) &&
           (!(permissions & VM_EXEC) || !(pte & NX));
}

bool vm_allows(const struct vm_space *s, user_ptr address, unsigned permissions) {
    uintptr_t span;
    return entry_allows(user_entry_at(s, address, &span), permissions);
}

void *vm_resolve(const struct vm_space *s, user_ptr address, unsigned permissions) {
    uintptr_t span;
    pte_t pte = user_entry_at(s, address, &span);
    if (device_entry(pte) || !entry_allows(pte, permissions)) return 0;
    if (lazy(pte)) {
        if (!vm_fault((struct vm_space *)s, address)) return 0;
        pte = user_entry_at(s, address, &span);
        if (!pte || lazy(pte) || device_entry(pte)) return 0;
    }
    return (void *)(((uintptr_t)(pte & ADDRESS) & ~(span - 1)) | (address & (span - 1)));
}

bool vm_mapped(const struct vm_space *s, user_ptr address) {
    uintptr_t span;
    return user_entry_at(s, address, &span) != 0;
}

bool vm_protect(struct vm_space *s, user_ptr address, unsigned permissions) {
    if ((address & (PAGE_SIZE - 1)) || (permissions && !user_permissions(address, permissions)))
        return false;
    pte_t *table = user_table(s, address);
    if (!table) return false;
    pte_t *pte = &table[index_at(address, 3)];
    if (lazy(*pte)) {
        unsigned old = lazy_permissions(*pte);
        store(pte, lazy_entry(permissions));
        if (old & ~permissions) epoch_advance();
        return true;
    }
    if (!(*pte & PRESENT) || device_entry(*pte)) return false;
    uintptr_t physical = (uintptr_t)(*pte & ADDRESS);
    if (vm_shared_page(physical)) return false;
    store(pte, user_entry(physical, permissions));
    epoch_advance();
    return true;
}

bool vm_clear(struct vm_space *s, user_ptr address) {
    if (address & (PAGE_SIZE - 1)) return false;
    pte_t *table = user_table(s, address);
    if (!table) return false;
    pte_t *pte = &table[index_at(address, 3)], entry = *pte;
    if (lazy(entry)) return true;
    uintptr_t physical = (uintptr_t)(entry & ADDRESS);
    if (!(entry & PRESENT) || vm_shared_page(physical) || device_entry(entry)) return false;
    /* The page goes back to the pool; the next touch commits a new one. */
    store(pte, lazy_entry(entry_permissions(entry)));
    free_user_page(physical);
    --s->mapped_pages;
    epoch_advance();
    return true;
}

static bool copy_from_page(const struct vm_space *s, void *out, user_ptr address, size_t n) {
    pte_t *table = user_table(s, address);
    if (!table) {
        pte_t block = user_block(s, address);
        if (!entry_allows(block, VM_READ)) return false;
        memcpy(out,
               (void *)(((uintptr_t)(block & ADDRESS) & ~(uintptr_t)(L3_SPAN - 1)) |
                        (address & (uintptr_t)(L3_SPAN - 1))),
               n);
        return true;
    }
    pte_t *pte = &table[index_at(address, 3)], entry = load(pte);
    if (entry && !device_entry(entry)) {
        void *source = vm_resolve(s, address, VM_READ);
        if (source) memcpy(out, source, n);
        return source != 0;
    }
    struct spinlock *ranges = &((struct vm_space *)s)->ranges;
    spin_lock(ranges);
    entry = load(pte);
    if (device_entry(entry)) {
        bool readable = entry_allows(entry, VM_READ);
        if (readable)
            memcpy(out, (void *)((uintptr_t)(entry & ADDRESS) | (address & (PAGE_SIZE - 1))), n);
        spin_unlock(ranges);
        return readable;
    }
    spin_unlock(ranges);
    if (!entry) return false;
    void *source = vm_resolve(s, address, VM_READ);
    if (source) memcpy(out, source, n);
    return source != 0;
}

bool vm_copy_from_user(const struct vm_space *s, void *out, user_ptr address, size_t size) {
    if (size && (size - 1 > (user_ptr)-1 - address)) return false;
    unsigned char *destination = out;
    while (size) {
        size_t n = PAGE_SIZE - (address & (PAGE_SIZE - 1));
        if (n > size) n = size;
        if (!copy_from_page(s, destination, address, n)) return false;
        destination += n;
        address += n;
        size -= n;
    }
    return true;
}

static bool copy_to_page(const struct vm_space *s, user_ptr address, const void *data, size_t n) {
    pte_t *table = user_table(s, address);
    if (!table) return false;
    pte_t *pte = &table[index_at(address, 3)], entry = load(pte);
    if (entry && !device_entry(entry)) {
        void *destination = vm_resolve(s, address, VM_WRITE);
        if (destination) memcpy(destination, data, n);
        return destination != 0;
    }
    struct spinlock *ranges = &((struct vm_space *)s)->ranges;
    spin_lock(ranges);
    entry = load(pte);
    if (device_entry(entry)) {
        bool writable = entry_allows(entry, VM_WRITE);
        if (writable)
            memcpy((void *)((uintptr_t)(entry & ADDRESS) | (address & (PAGE_SIZE - 1))), data, n);
        spin_unlock(ranges);
        return writable;
    }
    spin_unlock(ranges);
    if (!entry) return false;
    void *destination = vm_resolve(s, address, VM_WRITE);
    if (destination) memcpy(destination, data, n);
    return destination != 0;
}

static bool writable_range(const struct vm_space *s, user_ptr address, size_t size) {
    if (size && size - 1 > (user_ptr)-1 - address) return false;
    for (size_t offset = 0; offset < size;) {
        user_ptr at = address + (user_ptr)offset;
        pte_t *table = user_table(s, at);
        if (!table) return false;
        pte_t entry = load(&table[index_at(at, 3)]);
        if (device_entry(entry)) {
            if (!entry_allows(entry, VM_WRITE)) return false;
        } else if (!vm_resolve(s, at, VM_WRITE))
            return false;
        size_t n = PAGE_SIZE - (at & (PAGE_SIZE - 1));
        offset += n < size - offset ? n : size - offset;
    }
    return true;
}

bool vm_copy_to_user(const struct vm_space *s, user_ptr address, const void *data, size_t size) {
    /* Never partially deliver an event. Within one page, as most are, one
     * walk checks and finds it. */
    if (size && (address & (PAGE_SIZE - 1)) + size <= PAGE_SIZE)
        return copy_to_page(s, address, data, size);
    if (!writable_range(s, address, size)) return false;
    const unsigned char *source = data;
    while (size) {
        size_t n = PAGE_SIZE - (address & (PAGE_SIZE - 1));
        if (n > size) n = size;
        if (!copy_to_page(s, address, source, n)) return false;
        source += n;
        address += n;
        size -= n;
    }
    return true;
}

/* The ranges the range allocator serves: the heap and the JIT window. */
static bool allocation_range(user_ptr lower, user_ptr upper) {
    return lower < upper && ((lower >= USER_HEAP_BASE && upper <= USER_HEAP_END) ||
                             (lower >= USER_JIT_BASE && upper <= USER_JIT_END));
}

bool vm_release(struct vm_space *s, user_ptr address, unsigned count) {
    if (!count || (address & (PAGE_SIZE - 1)) || address >= USER_END ||
        count > (USER_END - address) / PAGE_SIZE ||
        !allocation_range(address, address + (user_ptr)count * PAGE_SIZE))
        return false;
    for (unsigned i = 0; i < count; ++i) {
        user_ptr at = address + (user_ptr)i * PAGE_SIZE;
        pte_t *table = user_table(s, at), pte = table ? table[index_at(at, 3)] : 0;
        if (!lazy(pte) &&
            (!(pte & PRESENT) || vm_shared_page((uintptr_t)(pte & ADDRESS)) || device_entry(pte)))
            return false;
    }
    for (unsigned i = 0; i < count; ++i) {
        user_ptr at = address + (user_ptr)i * PAGE_SIZE;
        pte_t *pte = &user_table(s, at)[index_at(at, 3)], entry = *pte;
        store(pte, 0);
        if (lazy(entry)) continue;
        free_user_page((uintptr_t)(entry & ADDRESS));
        --s->mapped_pages;
    }
    release_empty_tables(s, address, count);
    epoch_advance(); /* The next entry to any space flushes the TLB. */
    return true;
}

/* Bytes from at to the end of its page table's span, or to end if that is
 * nearer. */
static user_ptr table_stretch(user_ptr at, user_ptr end) {
    user_ptr stretch = L3_SPAN - (at & (L3_SPAN - 1));
    return stretch < end - at ? stretch : end - at;
}

/* The first run of count free pages at a multiple of alignment pages in
 * [lower, upper), or 0. Lazy and retiring entries are not free. It goes
 * a table at a time, as in arch/arm32/mmu.c. */
static user_ptr find_range(const struct vm_space *s, unsigned count, unsigned alignment,
                           user_ptr lower, user_ptr upper) {
    if (!allocation_range(lower, upper) || ((lower | upper) & (PAGE_SIZE - 1)) ||
        count > (upper - lower) / PAGE_SIZE || !alignment || (alignment & (alignment - 1)) ||
        alignment > (upper - lower) / PAGE_SIZE)
        return 0;
    if (!s->root || !count) return 0;
    user_ptr step = (user_ptr)alignment * PAGE_SIZE;
    user_ptr start = (lower + step - 1) & ~(step - 1);
    unsigned free_run = 0; /* Free pages from start to at */
    for (user_ptr at = start; at < upper;) {
        user_ptr stretch = table_stretch(at, upper);
        const pte_t *table = user_table(s, at);
        if (!table) {
            if (count - free_run <= stretch / PAGE_SIZE) return start;
            free_run += (unsigned)(stretch / PAGE_SIZE);
            at += stretch;
            continue;
        }
        const pte_t *entry = &table[index_at(at, 3)], *end = entry + stretch / PAGE_SIZE;
        while (entry < end) {
            if (!load(entry)) {
                ++entry;
                at += PAGE_SIZE;
                if (++free_run == count) return start;
                continue;
            }
            /* Past the mapped run; the next may start at a multiple of step. */
            do {
                ++entry;
                at += PAGE_SIZE;
            } while (entry < end && load(entry));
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

bool vm_reserve(struct vm_space *s, user_ptr address, unsigned count, unsigned permissions) {
    if (!s->root || !count || (address & (PAGE_SIZE - 1)) || address < USER_BASE ||
        address >= USER_END || count > (USER_END - address) / PAGE_SIZE ||
        (permissions && (!user_permissions(address, permissions) ||
                         !user_permissions(address + (user_ptr)(count - 1) * PAGE_SIZE, permissions))))
        return false;
    user_ptr end = address + (user_ptr)count * PAGE_SIZE;
    for (user_ptr at = address, n; at < end; at += n) {
        n = table_stretch(at, end);
        const pte_t *table = user_table(s, at);
        if (!table && user_block(s, at)) return false;
        if (table)
            for (unsigned i = 0; i < n / PAGE_SIZE; ++i)
                if (load(&table[index_at(at, 3) + i])) return false;
    }
    /* Tables a failure leaves empty stay: the process's other threads may be
     * running, and a walk of theirs, or the kernel's, may be passing one. */
    for (user_ptr at = address; at < end; at += table_stretch(at, end))
        if (!new_user_table(s, at)) return false;
    for (user_ptr at = address, n; at < end; at += n) {
        n = table_stretch(at, end);
        pte_t *entry = &user_table(s, at)[index_at(at, 3)];
        spin_lock(&s->lock);
        for (unsigned i = 0; i < n / PAGE_SIZE; ++i) store(&entry[i], lazy_entry(permissions));
        spin_unlock(&s->lock);
    }
    return true;
}

user_ptr vm_reserve_range(struct vm_space *s, unsigned count, unsigned alignment, user_ptr lower,
                          user_ptr upper, unsigned permissions) {
    user_ptr start = find_range(s, count, alignment, lower, upper);
    return start && vm_reserve(s, start, count, permissions) ? start : 0;
}

#ifndef __i386__
user_ptr vm_map_device_pages(struct vm_space *s, const uintptr_t *physical, unsigned count) {
    if (!s->root || !physical || !count || count >= (USER_HEAP_END - USER_HEAP_BASE) / PAGE_SIZE)
        return 0;
    for (unsigned i = 0; i < count; ++i)
        if (!physical[i] || (physical[i] & ~ADDRESS)) return 0;
    spin_lock(&s->ranges);
    user_ptr start = find_range(s, count, 1, USER_HEAP_BASE, USER_HEAP_END);
    if (!start) {
        spin_unlock(&s->ranges);
        return 0;
    }
    user_ptr end = start + (user_ptr)count * PAGE_SIZE;
    for (user_ptr at = start; at < end; at += table_stretch(at, end))
        if (!new_user_table(s, at)) {
            spin_unlock(&s->ranges);
            return 0;
        }
    pte_t flags = PRESENT | WRITABLE | USER | ACCESSED | DIRTY | NX | DEVICE;
    for (unsigned i = 0; i < count; ++i) {
        user_ptr at = start + (user_ptr)i * PAGE_SIZE;
        store(&user_table(s, at)[index_at(at, 3)], (pte_t)physical[i] | flags);
    }
    spin_unlock(&s->ranges);
    return start;
}

uint64_t vm_unmap_device_pages(struct vm_space *s, user_ptr address, unsigned count) {
    spin_lock(&s->ranges);
    for (unsigned i = 0; i < count; ++i) {
        user_ptr at = address + (user_ptr)i * PAGE_SIZE;
        pte_t *table = user_table(s, at);
        if (!table || !device_entry(load(&table[index_at(at, 3)])))
            panic("device mapping corrupt");
        store(&table[index_at(at, 3)], 0);
    }
    if (count < 64) {
        for (unsigned i = 0; i < count; ++i) {
            user_ptr at = address + (user_ptr)i * PAGE_SIZE;
            __asm__ volatile("invlpg (%0)" : : "r"(at) : "memory");
        }
    } else {
        load_root(kernel_space.root);
    }
    epoch_advance();
    uint64_t unmap_epoch = vm_epoch();
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    spin_unlock(&s->ranges);
    return unmap_epoch;
}
#endif

bool vm_unmap_begin(struct vm_space *s, user_ptr address, unsigned count) {
    if (!count || (address & (PAGE_SIZE - 1)) || address >= USER_END ||
        count > (USER_END - address) / PAGE_SIZE ||
        !allocation_range(address, address + (user_ptr)count * PAGE_SIZE))
        return false;
    user_ptr end = address + (user_ptr)count * PAGE_SIZE;
    for (user_ptr at = address, n; at < end; at += n) {
        n = table_stretch(at, end);
        const pte_t *table = user_table(s, at);
        if (!table) return false;
        for (unsigned i = 0; i < n / PAGE_SIZE; ++i) {
            pte_t pte = table[index_at(at, 3) + i];
            if (!lazy(pte) && (!(pte & PRESENT) || vm_shared_page((uintptr_t)(pte & ADDRESS)) ||
                               device_entry(pte)))
                return false;
        }
    }
    for (user_ptr at = address, n; at < end; at += n) {
        n = table_stretch(at, end);
        pte_t *entry = &user_table(s, at)[index_at(at, 3)];
        for (unsigned i = 0; i < n / PAGE_SIZE; ++i)
            store(&entry[i], lazy(entry[i]) ? RETIRED : (entry[i] & ADDRESS) | FREEING);
    }
    epoch_advance();
    return true;
}

void vm_unmap_page(struct vm_space *s, user_ptr address) {
    pte_t *table = user_table(s, address);
    pte_t *pte = table ? &table[index_at(address, 3)] : 0;
    if (pte && *pte == RETIRED) return; /* It was lazy. */
    if (!pte || (*pte & ~ADDRESS) != FREEING) panic("retiring mapping corrupt");
    uintptr_t physical = (uintptr_t)(*pte & ADDRESS);
    /* The process's threads may be touching their first pages elsewhere. */
    spin_lock(&s->lock);
    store(pte, RETIRED);
    --s->mapped_pages;
    spin_unlock(&s->lock);
    free_user_page(physical);
}

void vm_unmap_end(struct vm_space *s, user_ptr address, unsigned count) {
    user_ptr end = address + (user_ptr)count * PAGE_SIZE;
    for (user_ptr at = address, n; at < end; at += n) {
        n = table_stretch(at, end);
        pte_t *table = user_table(s, at);
        if (!table) panic("retired mapping corrupt");
        pte_t *entry = &table[index_at(at, 3)];
        for (unsigned i = 0; i < n / PAGE_SIZE; ++i) {
            if (entry[i] != RETIRED) panic("retired mapping corrupt");
            store(&entry[i], 0);
        }
    }
    release_empty_tables(s, address, count);
    epoch_advance(); /* CPUs may hold walks through the freed tables. */
}
