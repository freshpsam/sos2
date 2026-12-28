#include "memory/vm.h"
#include "platform.h"
#include "process/kernel_io.h"
#include "boot/memory.h"
#include "boot/runtime_files.h"
#include "machine.h"
#include "board.h"
#include "arch/mmu.h"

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
 * (sdk/include/user_abi.h), whose page directory is made with the space: the CPU
 * reads the four entries when CR3 is written, so they never change after.
 * boot.S's map covers all 4 GiB, which is all x86 reaches. Entries are 64
 * bits; x86 writes them with CMPXCHG8B, so that no walk sees half of one. */
#define ENTRIES 512
#define L3_SPAN 0x200000ull /* bytes one page table maps */
#define GIB     0x40000000ull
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

static unsigned index_at(uint64_t address, unsigned level) {
    return (unsigned)(address >> (39 - 9 * level)) & (ENTRIES - 1);
}

/* The next-level table an entry points to, allocated (zeroed) if absent and
 * wanted. */
static pte_t *next_table(pte_t *entry, bool allocate, pte_t flags) {
    pte_t value = pte_load(entry);
    if (!(value & PRESENT)) {
        if (!allocate || value) return 0;
        pte_t *table = pages_alloc(1, 1);
        if (!table) return 0;
        /* Zeroed before it is linked: a mapping may add tables while the
         * process's other threads run (kernel/process/process.c). */
        value = (uintptr_t)table | flags;
        pte_store(entry, value);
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
    pte_t entry = pte_load(&root[address >> 30]);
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
    return (pte_t *)(uintptr_t)(pte_load(&s->root[0]) & ADDRESS);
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
        pte_store(&table[index_at(p, 3)], p | PRESENT | ACCESSED | DIRTY | GLOBAL | flags);
        if (!(p & 0xfffff)) boot_progress_poll();
        if (p == last) return true;
    }
}

static void kernel_unmap(uintptr_t address) {
    pte_t *table = leaf_table(kernel_root, address, true, TABLE);
    if (!table) panic("kernel page table allocation failed");
    pte_store(&table[index_at(address, 3)], 0);
}

void *vm_cpu_alloc(unsigned count) { return pages_alloc(count, 1); }

void vm_cpu_free(void *buffer, unsigned count) {
    if (!pages_free(buffer, count)) panic("CPU buffer ownership corrupt");
}

static void load_root(const pte_t *root) {
    __asm__ volatile("mov %0, %%cr3" : : "r"((uintptr_t)root) : "memory");
}

/* Writing CR3 drops every non-global translation (and on x86 reloads the
 * pointer table), so entering a space always starts from its tables; the
 * kernel's own are global and stay. */
void vm_enter(const struct vm_space *space, bool) {
    load_root(space->root);
}

void vm_leave(void) { load_root(kernel_space.root); }

uintptr_t x86_kernel_root(void) { return (uintptr_t)kernel_space.root; }

void x86_trampoline_page(bool writable) {
    pte_t *table = leaf_table(kernel_root, X86_TRAMPOLINE, true, TABLE);
    if (!table) panic("trampoline page table allocation failed");
    pte_store(&table[index_at(X86_TRAMPOLINE, 3)], X86_TRAMPOLINE | PRESENT | ACCESSED | DIRTY |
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
        pte_store(&boot_pd[v / L3_SPAN],
                  p | PRESENT | LARGE | ACCESSED | DIRTY | KERNEL_RW | caching);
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
    if (end > first && !early_map(first, end - first, write_combining ? COMBINING : UNCACHED))
        return 0;
    return (uintptr_t)start;
}
#endif

bool vm_init(const struct platform_devices *d) {
    /* The board's handoff found the kernel and the ramdisk (now the
     * resources) in RAM and apart (kernel/boot/memory.c). The page pool is
     * every large stretch of RAM the memory map reports (on x86, below the
     * user window) that is free of them, the reservations between them
     * withheld. */
    const struct machine *machine = machine_get();
    uintptr_t start = (uintptr_t)__image_start;
    uintptr_t resources = runtime_files_base();
    uint32_t resource_size = runtime_files_size();
    struct memory_region pool[BOOT_POOL_REGIONS];
    unsigned regions = boot_memory_pool(d, (uint64_t)PAGE_POOL_PAGES * PAGE_SIZE, pool);
    if (!regions) return false;
    uint64_t total = 0;
    for (unsigned n = 0; n < regions; ++n) {
        total += pool[n].size;
        for (unsigned i = 0; i < machine->device_count; ++i) {
            const struct machine_mapping *r = &machine->devices[i];
            if (overlap(pool[n].start, pool[n].start + pool[n].size, r->start,
                        (uint64_t)r->start + r->size))
                return false;
        }
    }
#ifndef __i386__
    /* A pool past the boot map (a PC's RAM mostly lies above 4 GiB) on
     * whole 2 MiB pages, which boot.S's tables then reach: kernel_map
     * writes the first of the kernel's tables there. A stretch above 4 GiB
     * holding no whole 2 MiB page is left out. */
    for (unsigned n = 0; n < regions;) {
        uint64_t lower = pool[n].start, upper = lower + pool[n].size;
        if (upper > (1ull << 32)) {
            uint64_t high =
                lower < (1ull << 32) ? 1ull << 32 : (lower + L3_SPAN - 1) & ~(L3_SPAN - 1);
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

pte_t *mmu_slot(const struct vm_space *s, user_ptr address, bool make) {
    pte_t *level2 = directory(user_root(s), address, make, USER_TABLE);
    return level2 ? &level2[index_at(address, 2)] : 0;
}

void mmu_free_root(struct vm_space *s) {
    pte_t *root = user_root(s);
    for (uint64_t at = USER_BASE; at < USER_END; at += GIB) {
        pte_t *level2 = directory(root, at, false, 0);
        if (level2) vm_cpu_free(level2, 1);
    }
    if (root != s->root) vm_cpu_free(root, 1);
    vm_cpu_free(s->root, 1);
}

#ifndef __i386__
user_ptr vm_map_device_pages(struct vm_space *s, const uintptr_t *physical, unsigned count) {
    if (!s->root || !physical || !count || count >= (USER_HEAP_END - USER_HEAP_BASE) / PAGE_SIZE)
        return 0;
    for (unsigned i = 0; i < count; ++i)
        if (!physical[i] || (physical[i] & ~ADDRESS)) return 0;
    spin_lock(&s->ranges);
    user_ptr start = vm_device_range(s, count);
    pte_t flags = PRESENT | WRITABLE | USER | ACCESSED | DIRTY | NX | DEVICE;
    for (unsigned i = 0; start && i < count; ++i)
        pte_store(vm_entry(s, start + (user_ptr)i * PAGE_SIZE, false), (pte_t)physical[i] | flags);
    spin_unlock(&s->ranges);
    return start;
}

uint64_t vm_unmap_device_pages(struct vm_space *s, user_ptr address, unsigned count) {
    spin_lock(&s->ranges);
    for (unsigned i = 0; i < count; ++i) {
        pte_t *pte = vm_entry(s, address + (user_ptr)i * PAGE_SIZE, false);
        if (!pte || !pte_device(pte_load(pte))) panic("device mapping corrupt");
        pte_store(pte, 0);
    }
    if (count < 64) {
        for (unsigned i = 0; i < count; ++i) {
            user_ptr at = address + (user_ptr)i * PAGE_SIZE;
            __asm__ volatile("invlpg (%0)" : : "r"(at) : "memory");
        }
    } else {
        load_root(kernel_space.root);
    }
    vm_epoch_advance();
    uint64_t unmap_epoch = vm_epoch();
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    vm_room_freed(s, address);
    spin_unlock(&s->ranges);
    return unmap_epoch;
}
#endif
