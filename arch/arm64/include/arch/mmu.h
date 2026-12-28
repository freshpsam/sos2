#ifndef SOS2_ARCH_MMU_H
#define SOS2_ARCH_MMU_H
#include "memory/vm.h"

/* VMSAv8-64's descriptors (arch/arm64/mmu.c explains the memory types). */
#define DESCRIPTOR 3ull /* table (levels 1-2) or page (level 3) */
#define BLOCK      1ull /* 2 MiB at level 2 */
#define DEVICE     (0ull << 2)
#define NORMAL     (1ull << 2)
#define CACHED     (2ull << 2)
#define ATTRIBUTE  (7ull << 2)
#define USER       (1ull << 6) /* AP[1]: EL0 access */
#define READ_ONLY  (1ull << 7) /* AP[2] */
#define SHARED     (3ull << 8) /* inner shareable */
#define ACCESSED   (1ull << 10)
#define NOT_GLOBAL (1ull << 11)
#define PXN        (1ull << 53)
#define UXN        (1ull << 54)
#define XN         (PXN | UXN)
#define PXN_TABLE  (1ull << 59)
#define ADDRESS    0x0000fffffffff000ull
#define KERNEL_RW  0ull
#define KERNEL_RO  READ_ONLY
#define USER_RW    USER
#define USER_RO    (USER | READ_ONLY)

/* What kernel/memory/vm.c builds address spaces from: entries, each a
 * page's; TABLE_PAGES of them in a table; and the slots above the tables,
 * each a table's or a large page's, here level 2 descriptors. */
enum { TABLE_PAGES = 512 };

static inline pte_t pte_load(const pte_t *pte) { return *pte; }
static inline void pte_store(pte_t *pte, pte_t value) { *pte = value; }
static inline bool pte_present(pte_t pte) { return (pte & 3) == DESCRIPTOR; }
static inline uintptr_t pte_page(pte_t pte) { return pte & ADDRESS; }
static inline bool pte_device(pte_t) { return false; }

/* A process's page; without permissions the kernel's alone. */
static inline pte_t pte_user(uintptr_t physical, unsigned permissions) {
    return physical | DESCRIPTOR | CACHED | SHARED | ACCESSED | NOT_GLOBAL |
           (permissions ? ((permissions & VM_WRITE) ? USER_RW : USER_RO) : KERNEL_RW) |
           ((permissions & VM_EXEC) ? PXN : XN);
}

/* The permissions a present entry gives the process. */
static inline unsigned pte_permissions(pte_t pte) {
    if (!(pte & USER)) return 0;
    return VM_READ | ((pte & READ_ONLY) ? 0 : VM_WRITE) | ((pte & UXN) ? 0 : VM_EXEC);
}

pte_t *mmu_slot(const struct vm_space *s, user_ptr address, bool make);

/* Privileged instruction fetches never use a user table (PXNTable). */
static inline pte_t slot_of_table(const pte_t *table) {
    return (uintptr_t)table | DESCRIPTOR | PXN_TABLE;
}

static inline pte_t *slot_table(pte_t slot) {
    return (slot & 3) == DESCRIPTOR ? (pte_t *)(uintptr_t)(slot & ADDRESS) : 0;
}

/* A read-only block, and what one grants: 0 if the slot holds none. */
static inline pte_t slot_of_large(uintptr_t physical, unsigned permissions) {
    return (pte_user(physical, permissions) & ~3ull) | BLOCK;
}

static inline unsigned slot_permissions(pte_t slot) {
    return (slot & 3) == BLOCK ? pte_permissions(slot) : 0;
}

/* The stores to a table or an entry seen by every walk that follows. */
static inline void mmu_publish(void) { __asm__ volatile("dsb ishst" ::: "memory"); }

/* TLBI VMALLE1IS: every CPU's entries, and its walk caches', after the
 * entries' stores. */
static inline void mmu_tlb_invalidate_all(void) {
    __asm__ volatile("dsb ishst\n tlbi vmalle1is\n dsb ish\n isb" ::: "memory");
}

/* Every CPU's instruction cache, for a new executable page: lines of the
 * page's last use may remain under any alias. */
static inline void mmu_code_sync(void) {
    __asm__ volatile("dsb ish\n ic ialluis\n dsb ish\n isb" ::: "memory");
}

/* ARM32 alone runs with WXN. */
static inline bool mmu_writable_code_fault(const struct vm_space *) { return false; }

/* The kernel's own entry of a page dropped by every CPU. */
static inline void mmu_tlb_invalidate_page(uintptr_t address) {
    __asm__ volatile("dsb ishst\n tlbi vaae1is, %0\n dsb ish\n isb"
                     :
                     : "r"((uint64_t)address >> 12)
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
