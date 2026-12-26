#include "arm/arm.h"
#include "arch/mmu.h"

/* arch/arm/boot_cache.c's tables, in the descriptors and memory types of
 * arch/arm64/mmu.c: a level 2 table per GiB below 4 GiB, and level 3 tables
 * for each mapped range's partial 2 MiB ends, two per range at most. */
#define SPAN_2M 0x200000ull
enum { TABLES = 24 };

static pte_t root[TABLE_PAGES] __attribute__((aligned(4096)));
static pte_t tables[TABLES][TABLE_PAGES] __attribute__((aligned(4096)));
static unsigned used;

void boot_tables_init(void) {
    used = 0;
    for (unsigned i = 0; i < TABLE_PAGES; ++i)
        root[i] = i < 4 ? (pte_t)i << 30 | BLOCK | DEVICE | ACCESSED | XN : 0;
}

/* The table under entry. A block becomes one: 512 entries of `span` bytes
 * with the block's attributes, `kind` being a block or a page. */
static pte_t *split(pte_t *entry, uint64_t base, uint64_t span, pte_t kind) {
    if ((*entry & 3) == DESCRIPTOR) return slot_table(*entry);
    if (used == TABLES) return 0;
    pte_t *table = tables[used++], attributes = *entry & ~(ADDRESS | 3);
    for (unsigned i = 0; i < TABLE_PAGES; ++i) table[i] = (base + i * span) | attributes | kind;
    *entry = (uintptr_t)table | DESCRIPTOR;
    return table;
}

/* 2 MiB blocks where the range covers them, pages at its edges. A page shared
 * with an earlier range takes this range's attributes. */
bool boot_tables_map(uintptr_t start, size_t size, pte_t flags) {
    const uint64_t limit = 1ull << 32;
    if (!size || start >= limit || size > limit - start) return false;
    uint64_t end = (start + size + 4095) & ~4095ull;
    for (uint64_t at = start & ~4095ull; at < end;) {
        pte_t *level2 = split(&root[at >> 30], at & ~0x3fffffffull, SPAN_2M, BLOCK);
        if (!level2) return false;
        pte_t *entry = &level2[(at >> 21) & 511];
        if (!(at & (SPAN_2M - 1)) && end - at >= SPAN_2M && (*entry & 3) != DESCRIPTOR) {
            *entry = at | BLOCK | SHARED | ACCESSED | flags;
            at += SPAN_2M;
            continue;
        }
        pte_t *level3 = split(entry, at & ~(SPAN_2M - 1), 4096, DESCRIPTOR);
        if (!level3) return false;
        level3[(at >> 12) & 511] = at | DESCRIPTOR | SHARED | ACCESSED | flags;
        at += 4096;
    }
    return true;
}

void boot_tables_install(uint32_t control, bool data_cache) {
    arm_instruction_sync();
    uint64_t mmfr0;
    __asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(mmfr0));
    /* As arch/arm64/mmu.c's enable_translation, but walks past the caches:
     * these tables were written while the data cache was off. */
    uint64_t tcr = 25 | (3u << 12) | (1u << 23) | ((mmfr0 & 7) << 32);
    uint64_t mair = 0x04 | (0x44 << 8) | (0xff << 16);
    __asm__ volatile("msr mair_el1, %0\n msr tcr_el1, %1\n msr ttbr0_el1, %2\n isb\n"
                     "tlbi vmalle1\n dsb sy\n isb"
                     :
                     : "r"(mair), "r"(tcr), "r"((uintptr_t)root)
                     : "memory");
    uint64_t on = control | (1u << 0) | (data_cache ? 1u << 2 : 0) | (1u << 12); /* M, C, I */
    __asm__ volatile("dsb sy\n msr sctlr_el1, %0\n isb" : : "r"(on) : "memory");
}
