#include "vm.h"
#include "arch/mmu.h"
#include "boot/runtime_files.h"
#include "page_alloc.h"
#include "platform.h"
#include "process/kernel_io.h"

/* Address spaces, and the blocks of pages they share, above what
 * arch/<arch>/include/arch/mmu.h says of the CPU's page tables: an entry
 * maps a page, and a table TABLE_PAGES of them; the slot above a table holds
 * it, or a large page in its place, which only the shared blocks have. The
 * architecture's mmu.c has the kernel's own map, which every space's root
 * shares, and enters the spaces.
 * Entries the CPU ignores: LAZY awaits its first touch, with the
 * permissions its page will have from LAZY_SHIFT up; of a range being
 * unmapped, FREEING holds the page its retired translation mapped and
 * RETIRED held one freed since, or was lazy. */
enum { LAZY = 1 << 2, FREEING = 1 << 3, RETIRED = LAZY | FREEING, LAZY_SHIFT = 4 };
#define TABLE_SPAN ((user_ptr)TABLE_PAGES * PAGE_SIZE)

static bool lazy(pte_t entry) { return (entry & (3 | RETIRED)) == LAZY; }

static pte_t lazy_entry(unsigned permissions) { return LAZY | (pte_t)permissions << LAZY_SHIFT; }

static unsigned lazy_permissions(pte_t entry) { return (unsigned)(entry >> LAZY_SHIFT) & 7; }

static bool freeing(pte_t entry) { return (entry & (PAGE_SIZE - 1)) == FREEING; }

static bool shared_page(uintptr_t physical);

/* A present page of the process's own. */
static bool own(pte_t entry) {
    return pte_present(entry) && !pte_device(entry) && !shared_page(pte_page(entry));
}

static void free_page(pte_t entry) { vm_cpu_free((void *)pte_page(entry), 1); }

/* Mapping epoch: advanced (by the boot CPU, while that space is quiescent)
 * whenever a user mapping is removed, downgraded or made executable, user code
 * changes, or an address space is destroyed. Adding mappings never needs it:
 * TLBs do not cache faulting entries, and a first touch's executable page
 * has every CPU's instruction cache invalidated (vm_fault). A CPU that
 * re-enters the same space at the same epoch may keep its TLB entries,
 * instruction cache and branch state. CPU 0 is its only writer, and on ARM
 * it lies in non-cacheable memory, where exclusive instructions are not
 * guaranteed to work. A word, which every CPU reads and writes whole: on 32
 * bits it would take years of changes to wrap back to a value a CPU last
 * saw. */
static uintptr_t epoch;

void vm_epoch_advance(void) {
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&epoch, __atomic_load_n(&epoch, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
}

uint64_t vm_epoch(void) {
    uintptr_t value = __atomic_load_n(&epoch, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return value;
}

/* The slot over a user address, made with the tables above it if wanted, or
 * 0. */
static pte_t *slot_at(const struct vm_space *s, user_ptr address, bool make) {
    if (!s->root || address < USER_BASE || address >= USER_END) return 0;
    return mmu_slot(s, address, make);
}

/* A user address's entry, or 0 if no table holds it; with make, in a new
 * table where the slot is empty. That is zeroed before it is linked: a
 * mapping may add tables while the process's other threads run (process.c). */
pte_t *vm_entry(const struct vm_space *s, user_ptr address, bool make) {
    pte_t *slot = slot_at(s, address, make), entry = slot ? pte_load(slot) : 0;
    if (slot && !entry && make) {
        pte_t *table = vm_cpu_alloc(1);
        if (!table) return 0;
        mmu_publish();
        entry = slot_of_table(table);
        pte_store(slot, entry);
    }
    pte_t *table = slot_table(entry);
    return table ? &table[address / PAGE_SIZE % TABLE_PAGES] : 0;
}

/* The large page over a user address, or 0. */
static pte_t large_at(const struct vm_space *s, user_ptr address) {
    const pte_t *slot = slot_at(s, address, false);
    pte_t entry = slot ? pte_load(slot) : 0;
    return slot_permissions(entry) ? entry : 0;
}

/* Frees the tables left empty over count pages from address. A CPU that
 * left the space keeps its walks through them (vm_leave) and could follow
 * one speculatively into whatever a freed page holds next, so they go back
 * only after every CPU's walk caches are invalidated, once a batch. */
static void release_empty_tables(struct vm_space *s, user_ptr address, unsigned count) {
    pte_t *unlinked[32];
    unsigned n = 0;
    user_ptr last = (address + (user_ptr)(count - 1) * PAGE_SIZE) & ~(TABLE_SPAN - 1);
    for (user_ptr at = address & ~(TABLE_SPAN - 1);; at += TABLE_SPAN) {
        pte_t *table = vm_entry(s, at, false);
        unsigned i = 0;
        while (table && i < TABLE_PAGES && !table[i]) ++i;
        if (i == TABLE_PAGES) {
            pte_store(slot_at(s, at, false), 0);
            unlinked[n++] = table;
        }
        if (n && (n == 32 || at == last)) {
            mmu_tlb_invalidate_all();
            while (n) vm_cpu_free(unlinked[--n], 1);
        }
        if (at == last) break;
    }
}

static void shared_release(struct vm_space *s);

/* On the service worker: a page of a gigabyte frees for a second or more, so
 * the desktop runs every 16 pages, as while a shared block is freed. */
void vm_destroy(struct vm_space *s) {
    if (s->root) {
        /* No CPU walks the space's root any more, but each may keep walks
         * through its tables (vm_leave): gone before any table is freed. */
        mmu_tlb_invalidate_all();
        unsigned freed = 0;
        for (user_ptr at = USER_BASE; at < USER_END; at += TABLE_SPAN) {
            pte_t *table = vm_entry(s, at, false);
            if (!table) continue;
            for (unsigned i = 0; i < TABLE_PAGES; ++i) {
                pte_t entry = table[i];
                /* Also the pages that an unmapping in progress holds. */
                if (!pte_present(entry) && !freeing(entry)) continue;
                table[i] = 0;
                if (freeing(entry) || own(entry)) free_page(entry);
                if ((++freed & 15) == 0) kernel_io_wait();
            }
            vm_cpu_free(table, 1);
        }
        mmu_free_root(s);
        vm_epoch_advance();
        shared_release(s);
    }
    *s = (struct vm_space){0};
}

/* Writable and executable at once only in the JIT window, which x86 leaves
 * empty (sdk/include/user_abi.h); the kernel lets only web page processes
 * map it so (syscall.c). None at all is the kernel's alone: mapped
 * and counted, but inaccessible to the process. */
static bool permitted(user_ptr address, unsigned permissions) {
    if (!permissions) return true;
    return (permissions & VM_READ) && !(permissions & ~7u) &&
           ((permissions & (VM_WRITE | VM_EXEC)) != (VM_WRITE | VM_EXEC) ||
            (address >= USER_JIT_BASE && address < USER_JIT_END));
}

static bool writable_code(unsigned permissions) {
    return (permissions & (VM_WRITE | VM_EXEC)) == (VM_WRITE | VM_EXEC);
}

bool vm_map(struct vm_space *s, user_ptr address, unsigned permissions) {
    if ((address & (PAGE_SIZE - 1)) || s->mapped_pages >= USER_MEMORY_QUOTA ||
        !permitted(address, permissions))
        return false;
    pte_t *pte = vm_entry(s, address, true);
    if (!pte || *pte) return false;
    void *page = vm_cpu_alloc(1);
    if (!page) {
        release_empty_tables(s, address, 1);
        return false;
    }
    if (writable_code(permissions)) s->writable_code = true;
    pte_store(pte, pte_user((uintptr_t)page, permissions));
    ++s->mapped_pages;
    if (permissions & VM_EXEC) vm_epoch_advance();
    return true;
}

bool vm_fault(struct vm_space *s, user_ptr address) {
    pte_t *pte = vm_entry(s, address, false);
    if (!pte) return large_at(s, address) != 0;
    pte_t entry = pte_load(pte);
    if (pte_present(entry)) return true;
    if (!lazy(entry) || !lazy_permissions(entry)) return false;
    /* The page is made ready outside the lock, which then holds only the
     * entry's change; one that lost the race to another CPU goes back.
     * Every CPU's instruction cache is invalidated before an executable
     * page's entry is there, so that none fetches stale lines through it. */
    void *page = vm_cpu_alloc(1);
    if (!page) return false;
    bool synced = (lazy_permissions(entry) & VM_EXEC) != 0;
    if (synced) mmu_code_sync();
    spin_lock(&s->lock);
    entry = pte_load(pte);
    bool commit = lazy(entry) && lazy_permissions(entry) && s->mapped_pages < USER_MEMORY_QUOTA;
    if (commit) {
        if ((lazy_permissions(entry) & VM_EXEC) && !synced) mmu_code_sync();
        pte_store(pte, pte_user((uintptr_t)page, lazy_permissions(entry)));
        mmu_publish();
        ++s->mapped_pages;
    }
    bool present = pte_present(pte_load(pte));
    spin_unlock(&s->lock);
    if (!commit) vm_cpu_free(page, 1);
    return present;
}

/* Whether what an entry, mapped or lazy, or a large page grants is enough. */
static bool allows(unsigned granted, unsigned permissions) {
    return granted && !(permissions & ~granted);
}

static bool entry_allows(pte_t entry, unsigned permissions) {
    return allows(lazy(entry)          ? lazy_permissions(entry)
                  : pte_present(entry) ? pte_permissions(entry)
                                       : 0,
                  permissions);
}

bool vm_allows(const struct vm_space *s, user_ptr address, unsigned permissions) {
    const pte_t *pte = vm_entry(s, address, false);
    return pte ? entry_allows(pte_load(pte), permissions)
               : allows(slot_permissions(large_at(s, address)), permissions);
}

/* vm_resolve through address's entry, 0 without a table: first touch commits
 * its page. A device page has no such pointer, as CPU 0 may take it out
 * while the process runs (vm_unmap_device): copy_page reaches it instead. */
static void *resolve(const struct vm_space *s, const pte_t *pte, user_ptr address,
                     unsigned permissions) {
    pte_t entry = pte ? pte_load(pte) : large_at(s, address);
    if (!pte)
        return allows(slot_permissions(entry), permissions)
                   ? (void *)((pte_page(entry) & ~(uintptr_t)(TABLE_SPAN - 1)) |
                              (uintptr_t)(address & (TABLE_SPAN - 1)))
                   : 0;
    if (pte_device(entry) || !entry_allows(entry, permissions)) return 0;
    if (lazy(entry)) {
        if (!vm_fault((struct vm_space *)s, address)) return 0;
        entry = pte_load(pte);
        if (!pte_present(entry) || pte_device(entry)) return 0;
    }
    return (void *)(pte_page(entry) | (uintptr_t)(address & (PAGE_SIZE - 1)));
}

void *vm_resolve(const struct vm_space *s, user_ptr address, unsigned permissions) {
    return resolve(s, vm_entry(s, address, false), address, permissions);
}

bool vm_mapped(const struct vm_space *s, user_ptr address) {
    const pte_t *pte = vm_entry(s, address, false);
    if (!pte) return large_at(s, address) != 0;
    pte_t entry = pte_load(pte);
    return pte_present(entry) || lazy(entry);
}

bool vm_protect(struct vm_space *s, user_ptr address, unsigned permissions) {
    if ((address & (PAGE_SIZE - 1)) || !permitted(address, permissions)) return false;
    pte_t *pte = vm_entry(s, address, false), entry = pte ? *pte : 0;
    if (writable_code(permissions) && (lazy(entry) || own(entry))) s->writable_code = true;
    if (lazy(entry)) {
        pte_store(pte, lazy_entry(permissions));
        if (lazy_permissions(entry) & ~permissions) vm_epoch_advance();
        return true;
    }
    if (!own(entry)) return false;
    if (permissions & VM_EXEC) mmu_clean_page(pte_page(entry));
    pte_store(pte, pte_user(pte_page(entry), permissions));
    vm_epoch_advance();
    return true;
}

bool vm_clear(struct vm_space *s, user_ptr address) {
    if (address & (PAGE_SIZE - 1)) return false;
    pte_t *pte = vm_entry(s, address, false), entry = pte ? *pte : 0;
    if (lazy(entry)) return true;
    if (!own(entry)) return false;
    /* The page goes back to the pool; the next touch commits a new one. */
    pte_store(pte, lazy_entry(pte_permissions(entry)));
    free_page(entry);
    --s->mapped_pages;
    vm_epoch_advance();
    return true;
}

/* Copies n bytes between the kernel and one page of user memory that grants
 * it. A private page stays while the process runs, but CPU 0 may take a
 * device page out (vm_unmap_device) or put one in where an entry is empty:
 * such an entry is read, and its page used, under the ranges lock, which
 * vm_unmap_device holds, so that no copy lands in a buffer given back. */
static bool copy_page(const struct vm_space *s, user_ptr address, void *data, size_t n,
                      unsigned permission) {
    struct spinlock *ranges = &((struct vm_space *)s)->ranges;
    const pte_t *pte = vm_entry(s, address, false);
    pte_t entry = pte ? pte_load(pte) : 0;
    bool device = false;
    void *page = 0;
    if (pte && (!entry || pte_device(entry))) {
        spin_lock(ranges);
        entry = pte_load(pte);
        device = pte_device(entry);
        if (!device) spin_unlock(ranges);
        else if (entry_allows(entry, permission))
            page = (void *)(pte_page(entry) | (uintptr_t)(address & (PAGE_SIZE - 1)));
    }
    if (!device) page = resolve(s, pte, address, permission);
    if (page && permission == VM_WRITE) memcpy(page, data, n);
    else if (page) memcpy(data, page, n);
    if (device) spin_unlock(ranges);
    return page != 0;
}

static bool copy_pages(const struct vm_space *s, user_ptr address, unsigned char *data, size_t size,
                       unsigned permission) {
    while (size) {
        size_t n = PAGE_SIZE - (address & (PAGE_SIZE - 1));
        if (n > size) n = size;
        if (!copy_page(s, address, data, n, permission)) return false;
        data += n;
        address += (user_ptr)n;
        size -= n;
    }
    return true;
}

bool vm_copy_from_user(const struct vm_space *s, void *out, user_ptr address, size_t size) {
    return !(size && size - 1 > (user_ptr)-1 - address) &&
           copy_pages(s, address, out, size, VM_READ);
}

/* Whether the process may write every page, their lazy ones committed. */
static bool writable_range(const struct vm_space *s, user_ptr address, size_t size) {
    if (size && size - 1 > (user_ptr)-1 - address) return false;
    for (size_t offset = 0; offset < size;) {
        user_ptr at = address + (user_ptr)offset;
        const pte_t *pte = vm_entry(s, at, false);
        pte_t entry = pte ? pte_load(pte) : 0;
        if (pte_device(entry) ? !entry_allows(entry, VM_WRITE) : !resolve(s, pte, at, VM_WRITE))
            return false;
        size_t n = PAGE_SIZE - (at & (PAGE_SIZE - 1));
        offset += n < size - offset ? n : size - offset;
    }
    return true;
}

bool vm_copy_to_user(const struct vm_space *s, user_ptr address, const void *data, size_t size) {
    /* Never partially deliver an event: a copy across pages checks them all
     * first, and fails part way only if a device mapping leaves meanwhile.
     * Within one page, as most are, one walk checks and finds it. */
    bool one = size && (address & (PAGE_SIZE - 1)) + size <= PAGE_SIZE;
    return (one || writable_range(s, address, size)) &&
           copy_pages(s, address, (unsigned char *)data, size, VM_WRITE);
}

void vm_code_sync(const struct vm_space *s, user_ptr address, size_t size) {
    user_ptr end = address + (user_ptr)size;
    for (user_ptr at = address & ~(user_ptr)(PAGE_SIZE - 1); at < end; at += PAGE_SIZE) {
        const pte_t *pte = vm_entry(s, at, false);
        pte_t entry = pte ? pte_load(pte) : 0;
        /* A page never touched holds no code yet, and its first touch syncs
         * (vm_fault). */
        if (own(entry)) mmu_clean_page(pte_page(entry));
    }
    mmu_code_sync();
}

bool vm_code_fault(const struct vm_space *s) { return mmu_writable_code_fault(s); }

/* Bytes from at to the end of its table's span, or to end if that is
 * nearer. */
static user_ptr stretch(user_ptr at, user_ptr end) {
    user_ptr bytes = TABLE_SPAN - (at & (TABLE_SPAN - 1));
    return bytes < end - at ? bytes : end - at;
}

/* The ranges the range allocator serves: the heap and the JIT window. */
static bool allocation_range(user_ptr lower, user_ptr upper) {
    return lower < upper && ((lower >= USER_HEAP_BASE && upper <= USER_HEAP_END) ||
                             (lower >= USER_JIT_BASE && upper <= USER_JIT_END));
}

/* The first run of count free pages at a multiple of alignment pages in
 * [lower, upper), or 0. Lazy and retiring entries are not free. It goes
 * a table at a time, as a search without a hint (vm_place) passes every
 * mapping of the heap: a page at a time, that took 1-3 ms on the Nexus 5. */
static user_ptr find_range(const struct vm_space *s, unsigned count, unsigned alignment,
                           user_ptr lower, user_ptr upper) {
    if (!allocation_range(lower, upper) || ((lower | upper) & (PAGE_SIZE - 1)) ||
        count > (upper - lower) / PAGE_SIZE || !alignment || (alignment & (alignment - 1)) ||
        alignment > (upper - lower) / PAGE_SIZE || !s->root || !count)
        return 0;
    user_ptr step = (user_ptr)alignment * PAGE_SIZE;
    user_ptr start = (lower + step - 1) & ~(step - 1);
    unsigned free_run = 0; /* Free pages from start to at */
    for (user_ptr at = start; at < upper;) {
        user_ptr bytes = stretch(at, upper);
        const pte_t *entry = vm_entry(s, at, false);
        if (!entry) {
            if (count - free_run <= bytes / PAGE_SIZE) return start;
            free_run += (unsigned)(bytes / PAGE_SIZE);
            at += bytes;
            continue;
        }
        const pte_t *end = entry + bytes / PAGE_SIZE;
        while (entry < end) {
            if (!pte_load(entry)) {
                ++entry;
                at += PAGE_SIZE;
                if (++free_run == count) return start;
                continue;
            }
            /* Past the mapped run; the next may start at a multiple of step. */
            do {
                ++entry;
                at += PAGE_SIZE;
            } while (entry < end && pte_load(entry));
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

/* The tables of count pages from address, those missing made. Tables a
 * failure leaves empty stay: the process's other threads may be running,
 * and a walk of theirs, or the kernel's, may be passing one. */
static bool make_tables(struct vm_space *s, user_ptr address, unsigned count) {
    user_ptr end = address + (user_ptr)count * PAGE_SIZE;
    for (user_ptr at = address; at < end; at += stretch(at, end))
        if (!vm_entry(s, at, true)) return false;
    return true;
}

bool vm_reserve(struct vm_space *s, user_ptr address, unsigned count, unsigned permissions) {
    if (!s->root || !count || (address & (PAGE_SIZE - 1)) || address < USER_BASE ||
        address >= USER_END || count > (USER_END - address) / PAGE_SIZE ||
        !permitted(address, permissions) ||
        !permitted(address + (user_ptr)(count - 1) * PAGE_SIZE, permissions))
        return false;
    user_ptr end = address + (user_ptr)count * PAGE_SIZE;
    for (user_ptr at = address, n; at < end; at += n) {
        n = stretch(at, end);
        const pte_t *entry = vm_entry(s, at, false);
        if (!entry && large_at(s, at)) return false;
        for (unsigned i = 0; entry && i < n / PAGE_SIZE; ++i)
            if (pte_load(&entry[i])) return false;
    }
    if (!make_tables(s, address, count)) return false;
    if (writable_code(permissions)) s->writable_code = true;
    for (user_ptr at = address, n; at < end; at += n) {
        n = stretch(at, end);
        pte_t *entry = vm_entry(s, at, false);
        spin_lock(&s->lock);
        for (unsigned i = 0; i < n / PAGE_SIZE; ++i) pte_store(&entry[i], lazy_entry(permissions));
        spin_unlock(&s->lock);
    }
    return true;
}

static bool jit_range(user_ptr address) {
    return address >= USER_JIT_BASE && address < USER_JIT_END;
}

/* A search resumes where earlier ones for such runs ended. A range of just
 * the pages asked for is the place itself, which they say nothing about. */
user_ptr vm_place(struct vm_space *s, unsigned count, unsigned alignment, user_ptr lower,
                  user_ptr upper, unsigned permissions) {
    bool jit = jit_range(lower), exact = count == (upper - lower) / PAGE_SIZE;
    user_ptr known = exact ? lower : jit ? USER_JIT_BASE : USER_HEAP_BASE;
    struct range_hint *hint = 0;
    spin_lock(&s->ranges);
    for (unsigned i = 0; i < RANGE_HINTS && !exact; ++i)
        if (s->hints[jit][i].count == count && s->hints[jit][i].alignment == alignment)
            hint = &s->hints[jit][i];
    if (hint) known = hint->address;
    user_ptr from = known > lower ? known : lower;
    user_ptr address = find_range(s, count, alignment, from, upper);
    if (address && !vm_reserve(s, address, count, permissions)) address = 0;
    /* Only a search that covered the range from its start teaches anything;
     * a failure may be the page pool running out, not a lack of room. */
    if (address && from == known && !exact) {
        if (!hint) {
            hint = &s->hints[jit][s->next_hint[jit]];
            s->next_hint[jit] = (s->next_hint[jit] + 1) % RANGE_HINTS;
            hint->count = count;
            hint->alignment = alignment;
        }
        hint->address = address + (user_ptr)count * PAGE_SIZE;
    }
    spin_unlock(&s->ranges);
    return address;
}

/* A run of count pages may now start up to count - 1 pages below address, at
 * a multiple of its alignment (runs below a hint are shorter than count).
 * ARM32's JIT window is the end of its heap: room there is both's. */
void vm_room_freed(struct vm_space *s, user_ptr address) {
    for (unsigned jit = 0; jit < 2; ++jit) {
        user_ptr base = jit ? USER_JIT_BASE : USER_HEAP_BASE;
        if (address < base || address >= (jit ? USER_JIT_END : USER_HEAP_END)) continue;
        for (unsigned i = 0; i < RANGE_HINTS; ++i) {
            struct range_hint *hint = &s->hints[jit][i];
            if (!hint->count) continue;
            user_ptr reach = (user_ptr)(hint->count - 1) * PAGE_SIZE;
            user_ptr floor = address - base > reach ? address - reach : base;
            floor &= ~((user_ptr)hint->alignment * PAGE_SIZE - 1);
            if (floor < base) floor = base;
            if (hint->address > floor) hint->address = floor;
        }
    }
}

user_ptr vm_device_range(struct vm_space *s, unsigned count) {
    user_ptr start = find_range(s, count, 1, USER_HEAP_BASE, USER_HEAP_END);
    return start && make_tables(s, start, count) ? start : 0;
}

/* Whether count pages from address lie in an allocation range, all mapped
 * and the process's own. */
static bool own_range(const struct vm_space *s, user_ptr address, unsigned count) {
    if (!count || (address & (PAGE_SIZE - 1)) || address >= USER_END ||
        count > (USER_END - address) / PAGE_SIZE)
        return false;
    user_ptr end = address + (user_ptr)count * PAGE_SIZE;
    if (!allocation_range(address, end)) return false;
    for (user_ptr at = address, n; at < end; at += n) {
        n = stretch(at, end);
        const pte_t *entry = vm_entry(s, at, false);
        if (!entry) return false;
        for (unsigned i = 0; i < n / PAGE_SIZE; ++i)
            if (!lazy(entry[i]) && !own(entry[i])) return false;
    }
    return true;
}

bool vm_release(struct vm_space *s, user_ptr address, unsigned count) {
    if (!own_range(s, address, count)) return false;
    for (unsigned i = 0; i < count; ++i) {
        pte_t *pte = vm_entry(s, address + (user_ptr)i * PAGE_SIZE, false), entry = *pte;
        pte_store(pte, 0);
        if (lazy(entry)) continue;
        free_page(entry);
        --s->mapped_pages;
    }
    release_empty_tables(s, address, count);
    vm_room_freed(s, address);
    vm_epoch_advance(); /* The next entry to any space flushes the TLB. */
    return true;
}

bool vm_unmap_begin(struct vm_space *s, user_ptr address, unsigned count) {
    if (!own_range(s, address, count)) return false;
    user_ptr end = address + (user_ptr)count * PAGE_SIZE;
    for (user_ptr at = address, n; at < end; at += n) {
        n = stretch(at, end);
        pte_t *entry = vm_entry(s, at, false);
        for (unsigned i = 0; i < n / PAGE_SIZE; ++i)
            pte_store(&entry[i], lazy(entry[i]) ? RETIRED : pte_page(entry[i]) | FREEING);
    }
    vm_epoch_advance();
    return true;
}

void vm_unmap_page(struct vm_space *s, user_ptr address) {
    pte_t *pte = vm_entry(s, address, false), entry = pte ? *pte : 0;
    if (entry == RETIRED) return; /* It was lazy. */
    if (!freeing(entry)) panic("retiring mapping corrupt");
    /* The process's threads may be touching their first pages elsewhere. */
    spin_lock(&s->lock);
    pte_store(pte, RETIRED);
    --s->mapped_pages;
    spin_unlock(&s->lock);
    free_page(entry);
}

void vm_unmap_end(struct vm_space *s, user_ptr address, unsigned count) {
    user_ptr end = address + (user_ptr)count * PAGE_SIZE;
    for (user_ptr at = address, n; at < end; at += n) {
        n = stretch(at, end);
        pte_t *entry = vm_entry(s, at, false);
        for (unsigned i = 0; i < n / PAGE_SIZE; ++i) {
            if (!entry || entry[i] != RETIRED) panic("retired mapping corrupt");
            pte_store(&entry[i], 0);
        }
    }
    release_empty_tables(s, address, count);
    vm_room_freed(s, address);
    vm_epoch_advance(); /* The next entry to any space flushes the TLB. */
}

/* The shared blocks: the engine's, the GL library's and the page surfaces. The
 * service worker creates, maps and frees them: spawns and the reaper run
 * there one at a time. The desktop, between the worker's yields on the same
 * CPU, holds a surface it shows and frees one that neither it nor a space
 * keeps. */
static struct shared_block {
    uintptr_t base;
    unsigned pages, users;
    bool adopted; /* The resources' own pages */
    bool held;    /* A surface the desktop shows */
} blocks[VM_SHARED_BLOCKS] CPU_PRIVATE;
/* A bit for each block that has pages: a space's teardown asks about each of
 * its pages (shared_page). Both are in cached memory: only CPUs read them. */
static uint64_t blocks_active CPU_PRIVATE;

/* Whether a physical page is a shared block's. */
static bool shared_page(uintptr_t physical) {
    for (uint64_t left = blocks_active; left; left &= left - 1) {
        const struct shared_block *b = &blocks[__builtin_ctzll(left)];
        if (physical - b->base < (uintptr_t)b->pages * PAGE_SIZE) return true;
    }
    return false;
}

/* The block's pages yield every 64 KiB, so the desktop keeps running while
 * one is built or freed. */
void *vm_shared_create(unsigned block, unsigned pages) {
    if (blocks[block].pages || !pages) return 0;
    /* Lined up for sections or large pages; else 4 KiB pages. */
    unsigned char *data = pages_reserve(pages, TABLE_PAGES);
    if (!data) data = pages_reserve(pages, 1);
    if (!data) return 0;
    mmu_shared_own((uintptr_t)data, pages, true);
    for (unsigned i = 0; i < pages; ++i) {
        memset(data + (size_t)i * PAGE_SIZE, 0, PAGE_SIZE);
        if ((i & 15) == 15) kernel_io_wait();
    }
    blocks[block] = (struct shared_block){.base = (uintptr_t)data, .pages = pages};
    blocks_active |= UINT64_C(1) << block;
    return data;
}

/* A block's pages go back to the pool. Its entry goes first, so that a page
 * of it that the pool hands out again is never taken for a shared one. */
static void shared_free(struct shared_block *b) {
    struct shared_block gone = *b;
    blocks_active &= ~(UINT64_C(1) << (b - blocks));
    *b = (struct shared_block){0};
    if (gone.adopted) return;
    mmu_shared_own(gone.base, gone.pages, false);
    if (!pages_free((void *)gone.base, gone.pages)) panic("shared block ownership corrupt");
}

unsigned vm_surface_create(unsigned pages) {
    for (unsigned i = VM_SHARED_SURFACES; i < VM_SHARED_BLOCKS; ++i)
        if (!blocks[i].pages) return vm_shared_create(i, pages) ? i : 0;
    return 0;
}

void vm_surface_hold(unsigned block, bool held) {
    struct shared_block *b = &blocks[block];
    if (block < VM_SHARED_SURFACES || !b->pages) panic("page surface missing");
    b->held = held;
    if (!held && !b->users) shared_free(b);
}

/* The epoch has every CPU fetch the block's new code afresh. */
void vm_shared_publish(unsigned block) {
    mmu_shared_clean(blocks[block].base, blocks[block].pages);
    vm_epoch_advance();
}

bool vm_shared_adopt(unsigned block, const void *data, unsigned pages) {
    uintptr_t base = (uintptr_t)data, start = runtime_files_base();
    uint32_t size = runtime_files_size();
    if (blocks[block].pages || !pages || !size ||
        (base & ((uintptr_t)TABLE_PAGES * PAGE_SIZE - 1)) || base < start ||
        base - start > size || pages > (size - (base - start)) / PAGE_SIZE)
        return false;
    blocks[block] = (struct shared_block){.base = base, .pages = pages, .adopted = true};
    blocks_active |= UINT64_C(1) << block;
    /* The resources reached the point of coherency as they arrived. */
    vm_epoch_advance();
    return true;
}

bool vm_shared_active(unsigned block) { return blocks[block].pages != 0; }

void vm_shared_trim(void) {
    for (unsigned i = 0; i < VM_SHARED_BLOCKS; ++i) {
        struct shared_block *b = &blocks[i];
        if (b->pages && !b->users && !b->held) shared_free(b);
    }
}

bool vm_shared_range(unsigned block, unsigned page, unsigned count, uintptr_t *physical) {
    const struct shared_block *b = &blocks[block];
    if (!count || page >= b->pages || count > b->pages - page) return false;
    *physical = b->base + (uintptr_t)page * PAGE_SIZE;
    return true;
}

bool vm_map_shared(struct vm_space *s, unsigned block, user_ptr address, unsigned page,
                   unsigned count, unsigned permissions) {
    uintptr_t physical;
    if ((address & (PAGE_SIZE - 1)) || !vm_shared_range(block, page, count, &physical) ||
        !(permissions & VM_READ) || (permissions & ~(VM_READ | VM_EXEC)))
        return false;
    /* The space's reference to the block, one for all it maps of it. */
    if (!(s->shared & UINT64_C(1) << block)) ++blocks[block].users;
    s->shared |= UINT64_C(1) << block;
    for (unsigned done = 0, yielded = 0; done < count;) {
        user_ptr at = address + (user_ptr)done * PAGE_SIZE;
        uintptr_t from = physical + (uintptr_t)done * PAGE_SIZE;
        pte_t *slot = slot_at(s, at, true);
        if (!slot) return false;
        if (!*slot && count - done >= TABLE_PAGES && !((at | from) & (TABLE_SPAN - 1))) {
            mmu_publish();
            pte_store(slot, slot_of_large(from, permissions));
            done += TABLE_PAGES;
        } else {
            pte_t *pte = vm_entry(s, at, true);
            if (!pte || *pte) return false;
            pte_store(pte, pte_user(from, permissions));
            ++done;
        }
        if (done - yielded >= 256) { /* About a table's entries */
            yielded = done;
            kernel_io_wait();
        }
    }
    return true;
}

/* Drops a space's references, and with them the blocks no space maps any
 * more. */
static void shared_release(struct vm_space *s) {
    if (!s->shared) return;
    for (unsigned i = 0; i < VM_SHARED_BLOCKS; ++i) {
        if (!(s->shared & UINT64_C(1) << i)) continue;
        if (!blocks[i].users) panic("shared page block reference count");
        --blocks[i].users;
    }
    s->shared = 0;
    vm_shared_trim();
}
