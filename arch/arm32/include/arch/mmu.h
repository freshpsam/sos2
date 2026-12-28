#ifndef SOS2_ARCH_MMU_H
#define SOS2_ARCH_MMU_H
#include "memory/vm.h"

/* ARMv7-A's short descriptors (arch/arm32/mmu.c explains the memory types). */
enum {
    SMALL = 2,
    XN = 1,
    NORMAL = 1 << 6,
    CACHED = (1 << 6) | (3 << 2),
    ATTRIBUTE = CACHED,
    SHARED = 1 << 10,
    KERNEL_RW = 1 << 4,
    KERNEL_RO = (1 << 9) | (1 << 4),
    USER_RW = 3 << 4,
    USER_RO = (1 << 9) | (2 << 4),
    DEVICE = 1 << 2
};

/* A section's first-level descriptor (ARM DDI0406C B3.5.1): bits 1:0 = 10,
 * or 11 with PXN, which takes ID_MMFR0.VMSA >= 4. */
enum {
    TABLE = 1,
    TABLE_PXN = 4,
    SECTION = 2,
    SECTION_PXN = 1,
    SECTION_CACHED = (1 << 12) | (3 << 2),
    SECTION_SHARED = 1 << 16,
    SECTION_KERNEL_RW = 1 << 10,
    SECTION_USER_RO = (1 << 15) | (2 << 10),
    SECTION_XN = 1 << 4
};

/* What kernel/memory/vm.c builds address spaces from: entries, each a
 * page's; TABLE_PAGES of them in a table; and the slots above the tables,
 * each a table's or a large page's, here first-level descriptors. */
enum { TABLE_PAGES = 256 };

static inline pte_t pte_load(const pte_t *pte) { return *pte; }
static inline void pte_store(pte_t *pte, pte_t value) { *pte = value; }
static inline bool pte_present(pte_t pte) { return pte & SMALL; }
static inline uintptr_t pte_page(pte_t pte) { return pte & ~4095u; }

/* A GPU buffer's page (vm_map_device): the only user entries that are not
 * write-back cached. */
static inline bool pte_device(pte_t pte) { return (pte & SMALL) && (pte & CACHED) == NORMAL; }

/* A process's page; without permissions the kernel's alone. */
static inline pte_t pte_user(uintptr_t physical, unsigned permissions) {
    return physical | SMALL | CACHED | SHARED |
           (permissions ? ((permissions & VM_WRITE) ? USER_RW : USER_RO) : KERNEL_RW) |
           ((permissions & VM_EXEC) ? 0 : XN);
}

/* The permissions a present entry gives the process. */
static inline unsigned pte_permissions(pte_t pte) {
    if ((pte & (3 << 4)) == (1 << 4)) return 0;
    return VM_READ | ((pte & (1 << 9)) ? 0 : VM_WRITE) | ((pte & XN) ? 0 : VM_EXEC);
}

static inline pte_t *mmu_slot(const struct vm_space *s, user_ptr address, bool) {
    return &s->root[address >> 20];
}

/* PXN prevents privileged instruction fetches from user mappings. */
static inline pte_t slot_of_table(const pte_t *table) {
    return (uintptr_t)table | TABLE | TABLE_PXN;
}

static inline pte_t *slot_table(pte_t slot) {
    return (slot & 3) == TABLE ? (pte_t *)(uintptr_t)(slot & ~1023u) : 0;
}

/* A read-only section, and what one grants: 0 if the slot holds none. */
static inline pte_t slot_of_large(uintptr_t physical, unsigned permissions) {
    uint32_t features;
    __asm__ volatile("mrc p15, 0, %0, c0, c1, 4" : "=r"(features)); /* ID_MMFR0 */
    return physical | SECTION | SECTION_CACHED | SECTION_SHARED | SECTION_USER_RO |
           ((features & 15) >= 4 ? SECTION_PXN : 0) | ((permissions & VM_EXEC) ? 0 : SECTION_XN);
}

static inline unsigned slot_permissions(pte_t slot) {
    return slot & SECTION ? VM_READ | ((slot & SECTION_XN) ? 0 : VM_EXEC) : 0;
}

/* The stores to a table or an entry seen by every walk that follows. */
static inline void mmu_publish(void) { __asm__ volatile("dsb ishst" ::: "memory"); }

/* TLBIALLIS: every CPU's entries of any size, and its walk caches', after
 * the entries' stores. */
static inline void mmu_tlb_invalidate_all(void) {
    __asm__ volatile("dsb ishst\n mcr p15, 0, %0, c8, c3, 0\n dsb ish\n isb"
                     :
                     : "r"(0)
                     : "memory");
}

/* A fault at an instruction of a space with writable code (kernel/memory/vm.h)
 * on a CPU that still runs with SCTLR.WXN: the CPU drops it, and the
 * instruction may be tried again. */
bool mmu_writable_code_fault(const struct vm_space *space);

/* Every CPU's instruction cache and branch predictor (ICIALLUIS, BPIALLIS),
 * for a new executable page: lines of the page's last use may remain. */
static inline void mmu_code_sync(void) {
    __asm__ volatile("dsb ish\n mcr p15, 0, %0, c7, c1, 0\n mcr p15, 0, %0, c7, c1, 6\n"
                     "dsb ish\n isb"
                     :
                     : "r"(0)
                     : "memory");
}

/* The kernel's own entry of a page dropped by every CPU (TLBIMVAIS). */
static inline void mmu_tlb_invalidate_page(uintptr_t address) {
    __asm__ volatile("dsb ishst\n mcr p15, 0, %0, c8, c3, 1\n dsb ish\n isb"
                     :
                     : "r"(address)
                     : "memory");
}

/* A page's lines cleaned to the point of coherency and invalidated. */
void mmu_clean_page(uintptr_t address);
/* The kernel's entry for a page of the pool, and the page made cached or not
 * (arch/arm/alias.c). */
pte_t *mmu_kernel_entry(uintptr_t address);
void mmu_alias(uintptr_t address, bool cached);
/* A shared block's pages, yielding to the desktop between them: its own, with
 * a cached alias, or the pool's again; and its new code cleaned to the point
 * of coherency, where every CPU fetches it. */
void mmu_shared_own(uintptr_t base, unsigned pages, bool owned);
void mmu_shared_clean(uintptr_t base, unsigned pages);
/* Frees a space's root, and what of it is the space's own above the tables. */
void mmu_free_root(struct vm_space *s);
#endif
