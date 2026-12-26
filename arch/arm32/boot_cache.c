#include "arm/arm.h"
#include "arch/mmu.h"

/* arch/arm/boot_cache.c's tables, in the descriptors of arch/arm32/mmu.c. On
 * the Nexus 5 they first hold the kernel alone, from its entry (boot.S,
 * arm_early_mmu): with translation off nothing is execute-never, and Krait's
 * speculative instruction fetches reached memory its TrustZone protects,
 * which resets the phone, so its instruction cache and branch prediction
 * stay off until translation is on. Behind these tables only the kernel's
 * text is executable and everything else is Device memory, which is never
 * accessed speculatively; the data cache stays off, as it is with
 * translation off. The decoder then adds its ranges to the same tables. */
enum { TABLES = 384 };

static pte_t root[4096] __attribute__((aligned(16384)));
static pte_t tables[TABLES][TABLE_PAGES] __attribute__((aligned(1024)));
static unsigned used;

void boot_tables_init(void) {
    used = 0;
    for (unsigned i = 0; i < 4096; ++i)
        root[i] = (i << 20) | SECTION | SECTION_KERNEL_RW | SECTION_SHARED | SECTION_XN | DEVICE;
}

bool boot_tables_map(uintptr_t address, size_t size, pte_t flags) {
    if (!size || address > UINT32_MAX - (size - 1)) return false;
    uintptr_t last = (address + size - 1) & ~4095u;
    for (uintptr_t at = address & ~4095u;; at += 4096) {
        unsigned index = at >> 20;
        if ((root[index] & 3) != TABLE) {
            if (used == TABLES) return false;
            pte_t *table = tables[used++];
            for (unsigned i = 0; i < TABLE_PAGES; ++i)
                table[i] = (index << 20) | (i << 12) | SMALL | SHARED | DEVICE | KERNEL_RW | XN;
            root[index] = (uintptr_t)table | TABLE;
        }
        slot_table(root[index])[(at >> 12) & 255] = at | SMALL | SHARED | flags;
        if (at == last) return true;
    }
}

/* Client domain 0, TTBR0 alone, the TLB emptied. */
void boot_tables_install(uint32_t control, bool data_cache) {
    uint32_t zero = 0, domain = 1, ttbr = (uintptr_t)root;
    arm_instruction_sync();
    arm_memory_types();
    __asm__ volatile("mcr p15, 0, %0, c2, c0, 2\n mcr p15, 0, %1, c3, c0, 0\n"
                     "mcr p15, 0, %2, c2, c0, 0\n mcr p15, 0, %0, c8, c7, 0\n dsb sy\n isb"
                     :
                     : "r"(zero), "r"(domain), "r"(ttbr)
                     : "memory");
    __asm__ volatile("mcr p15, 0, %0, c1, c0, 0\n isb"
                     :
                     : "r"(arm_translated(control, data_cache))
                     : "memory");
}

#ifdef SOS2_BOARD_NEXUS5
static bool early; /* the tables in use since the entry (arm_early_mmu) */

void arm_early_mmu(void) {
    uint32_t control = arm_cache_control();
    if (early || (control & 5) || !boot_tables_kernel()) return; /* left as boot.S set it */
    boot_tables_install(control, false);
    early = true;
}

bool arm_boot_cache_early(void) { return early; }
#endif
