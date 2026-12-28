#ifndef SOS2_ARCH_MMU_H
#define SOS2_ARCH_MMU_H
#include "memory/vm.h"
#include "x64/x86.h"

/* x64's and x86's (PAE) entries, 64 bits in both (arch/x64/mmu.c). */
#define PRESENT    (1ull << 0)
#define WRITABLE   (1ull << 1)
#define USER       (1ull << 2)
#define UNCACHED   (3ull << 3) /* PCD | PWT */
#define COMBINING  (1ull << 3) /* PWT: PAT entry 1, write-combining (cpu.c) */
#define ACCESSED   (1ull << 5)
#define DIRTY      (1ull << 6)
#define LARGE      (1ull << 7) /* a 2 MiB page, in a PD entry */
#define GLOBAL     (1ull << 8)
#define DEVICE     (1ull << 9) /* GPU buffer page (vm_map_device_pages), not owned by space */
#define NX         (x86_features.nx ? 1ull << 63 : 0)
#define ADDRESS    0x000ffffffffff000ull
#define TABLE      (PRESENT | WRITABLE)
#define USER_TABLE (PRESENT | WRITABLE | USER)
#define KERNEL_RO  NX
#define KERNEL_RX  0ull
#define KERNEL_RW  (WRITABLE | NX)

/* What kernel/memory/vm.c builds address spaces from: entries, each a
 * page's; TABLE_PAGES of them in a table; and the slots above the tables,
 * each a table's or a large page's, here page directory entries. */
enum { TABLE_PAGES = 512 };

/* An entry, read or written whole. On 32-bit PAE x86 a plain 64-bit load can
 * tear between the low physical/present bits and the high NX bit. */
static inline pte_t pte_load(const pte_t *entry) {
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

static inline void pte_store(pte_t *entry, pte_t value) {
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

static inline bool pte_present(pte_t pte) { return pte & PRESENT; }
static inline uintptr_t pte_page(pte_t pte) { return (uintptr_t)(pte & ADDRESS); }
static inline bool pte_device(pte_t pte) {
    return (pte & (PRESENT | DEVICE)) == (PRESENT | DEVICE);
}

/* A process's page; without permissions the kernel's alone. */
static inline pte_t pte_user(uintptr_t physical, unsigned permissions) {
    pte_t entry = physical | PRESENT | ACCESSED | DIRTY;
    if (!permissions) return entry | KERNEL_RW;
    return entry | USER | ((permissions & VM_WRITE) ? WRITABLE : 0) |
           ((permissions & VM_EXEC) ? 0 : NX);
}

/* The permissions a present entry gives the process. Without NX the CPU
 * runs every page, and one is taken as executable if it is not writable. */
static inline unsigned pte_permissions(pte_t pte) {
    if (!(pte & USER)) return 0;
    bool exec = NX ? !(pte & NX) : !(pte & WRITABLE);
    return VM_READ | ((pte & WRITABLE) ? VM_WRITE : 0) | (exec ? VM_EXEC : 0);
}

pte_t *mmu_slot(const struct vm_space *s, user_ptr address, bool make);

static inline pte_t slot_of_table(const pte_t *table) { return (uintptr_t)table | USER_TABLE; }

static inline pte_t *slot_table(pte_t slot) {
    return (slot & (PRESENT | LARGE)) == PRESENT ? (pte_t *)(uintptr_t)(slot & ADDRESS) : 0;
}

/* A read-only 2 MiB page, and what one grants: 0 if the slot holds none. */
static inline pte_t slot_of_large(uintptr_t physical, unsigned permissions) {
    return pte_user(physical, permissions) | LARGE;
}

static inline unsigned slot_permissions(pte_t slot) {
    return (slot & (PRESENT | LARGE)) == (PRESENT | LARGE) ? pte_permissions(slot) : 0;
}

/* x86 orders its stores and keeps its caches and instruction fetches
 * coherent, and a CPU drops every user translation and walk as it leaves a
 * space (vm_leave writes CR3): what ARM does here, x86 need not. */
static inline void mmu_publish(void) {}
static inline void mmu_tlb_invalidate_all(void) {}
static inline void mmu_code_sync(void) {}
static inline bool mmu_writable_code_fault(const struct vm_space *) { return false; }
static inline void mmu_clean_page(uintptr_t) {}
static inline void mmu_shared_own(uintptr_t, unsigned, bool) {}
static inline void mmu_shared_clean(uintptr_t, unsigned) {}
/* Frees a space's root, and what of it is the space's own above the tables. */
void mmu_free_root(struct vm_space *s);
#endif
