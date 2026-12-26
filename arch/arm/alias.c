#include "arch/mmu.h"
#include "platform.h"
#include "process/kernel_io.h"

/* The kernel's own mapping of the page pool, on arm32 and arm64: free pages
 * and DMA are non-cacheable, and what only CPUs use, tables, buffers and
 * processes' pages, write-back cached while it is in use. */
void mmu_alias(uintptr_t address, bool cached) {
    pte_t *pte = mmu_kernel_entry(address);
    if (!pte) panic("missing user physical alias");
    pte_t old = *pte;
    if (pte_page(old) != address || !pte_present(old)) panic("invalid user physical alias");
    if (!cached) mmu_clean_page(address);
    /* Break before changing attributes. These shared kernel tables are
     * referenced by every address space; invalidate the global alias on all
     * CPUs before installing its new memory type. */
    *pte = 0;
    mmu_tlb_invalidate_page(address);
    *pte = (old & ~ATTRIBUTE) | (cached ? CACHED : NORMAL);
    __asm__ volatile("dsb ishst\n isb" ::: "memory");
    /* Lines may have been allocated speculatively before the break took
     * effect, and pages are zeroed through the uncached alias. Remove them
     * after the change in both directions (Arm mismatched-attribute rules),
     * or a reused page could read its previous owner's data. */
    mmu_clean_page(address);
}

void *vm_cpu_alloc(unsigned count) {
    void *buffer = pages_alloc(count, 1);
    if (buffer)
        for (unsigned i = 0; i < count; ++i)
            mmu_alias((uintptr_t)buffer + (uintptr_t)i * PAGE_SIZE, true);
    return buffer;
}

void vm_cpu_free(void *buffer, unsigned count) {
    /* Flush while the buffer is still owned. Free pages must have their
     * original uncached mapping before they can become DMA. */
    for (unsigned i = 0; i < count; ++i)
        mmu_alias((uintptr_t)buffer + (uintptr_t)i * PAGE_SIZE, false);
    if (!pages_free(buffer, count)) panic("CPU buffer ownership corrupt");
}

void mmu_shared_own(uintptr_t base, unsigned pages, bool owned) {
    for (unsigned i = 0; i < pages; ++i) {
        mmu_alias(base + (uintptr_t)i * PAGE_SIZE, owned);
        if ((i & 15) == 15) kernel_io_wait();
    }
}

void mmu_shared_clean(uintptr_t base, unsigned pages) {
    for (unsigned i = 0; i < pages; ++i) {
        mmu_clean_page(base + (uintptr_t)i * PAGE_SIZE);
        if ((i & 15) == 15) kernel_io_wait();
    }
}
