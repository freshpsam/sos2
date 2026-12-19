#ifndef SOS2_VM_H
#define SOS2_VM_H
#include "fdt.h"
#include "page_alloc.h"
#include "user_abi.h"
#include "arch/cpu.h"
#include "spinlock.h"

enum vm_permission { VM_READ = 1, VM_WRITE = 2, VM_EXEC = 4 };

/* A process's address space. Private memory is lazy: mapping it only marks
 * its entries, and a page is committed, zeroed, by its first touch: the
 * thread's own, as a fault taken on the CPU that runs it (vm_fault), or the
 * kernel's (vm_resolve). So memory a process maps and never touches costs no
 * RAM, and no mapping fails for want of it; the page pool or the process's
 * quota running out stops the thread that touches one page too many.
 * mapped_pages counts the committed pages.
 * lock covers the entries and mapped_pages wherever threads of the process
 * may be running; ranges, taken first, keeps apart the calls that place
 * ranges (the process's memory calls, which any CPU makes, and ARM32's
 * device mappings). What takes memory away (vm_protect, vm_clear,
 * vm_release, vm_unmap_*) needs the space quiescent instead: no thread of
 * the process on any CPU. */
struct vm_space {
    pte_t *root;
    unsigned mapped_pages; /* Private pages committed; shared pages are not owned. */
    uint64_t shared;       /* A bit for each shared block it maps (one reference each). */
    struct spinlock ranges, lock;
};

bool vm_init(const struct platform_devices *devices, uintptr_t dtb);
bool vm_secondary_init(void);
/* Supervisor-only, cached CPU buffers. Never hand these pages to DMA. The
 * caller must quiesce all users before free. */
void *vm_cpu_alloc(unsigned count);
void vm_cpu_free(void *buffer, unsigned count);

/* Immutable blocks of read-only pages, each shared by every address space
 * that maps it and freed with its last user: the engine's code and read-only
 * data, which every page runs, and the GL library's (/lib/gles), which
 * every process maps. Create, fill through the returned cached pointer,
 * publish, then map pages read-only. Shared pages cannot be unmapped,
 * protected or cleared. */
enum { VM_SHARED_ENGINE, VM_SHARED_LIBRARY, VM_SHARED_SURFACES, VM_SHARED_BLOCKS = 64 };

void *vm_shared_create(unsigned block, unsigned pages);
void vm_shared_publish(unsigned block);
/* Page surfaces (kernel/protection/page_host.c), the other blocks: each the
 * pixels a process presents, which the kernel writes and the process maps
 * read-only (user_start.surface). The service worker makes one, zeroed, for
 * a process it starts (vm_surface_create: the block, or 0); the desktop
 * holds the one it shows, which stays until neither it nor a space has it.
 * Both run on CPU 0. */
unsigned vm_surface_create(unsigned pages);
void vm_surface_hold(unsigned block, bool held);
/* A shared block without a copy: pages of the immutable resources that
 * already hold it, where they line up for sections or blocks, else false. */
bool vm_shared_adopt(unsigned block, const void *data, unsigned pages);
bool vm_shared_active(unsigned block);
void vm_shared_trim(void); /* Free the blocks that no address space maps. */
/* Maps some of count pages of a shared block from page at address, in 1 MiB
 * sections (2 MiB blocks elsewhere) where address and block line up, as a
 * table's 4 KiB entries otherwise; returns how many, 0 for none. */
unsigned vm_map_shared(struct vm_space *space, unsigned block, user_ptr address, unsigned page,
                       unsigned count, unsigned permissions);
/* All of them, yielding to the desktop (kernel_io_wait) about a table's
 * entries at a time; false if any is not. */
bool vm_map_shared_all(struct vm_space *space, unsigned block, user_ptr address, unsigned page,
                       unsigned count, unsigned permissions);
/* For the architecture's page tables (kernel/protection/vm_shared.c):
 * whether a physical page is a shared block's; the physical address of
 * count of a block's pages from page, false if it has fewer; and a space's
 * reference to a block, taken with its first mapping and released, with
 * blocks no space maps any more, when the space goes. */
bool vm_shared_page(uintptr_t physical);
bool vm_shared_range(unsigned block, unsigned page, unsigned count, uintptr_t *physical);
void vm_shared_use(struct vm_space *space, unsigned block);
void vm_shared_release(struct vm_space *space);
/* And the architecture's side (arch/<arch>/mmu.c): the pages a section or
 * large page spans, which a block lines up with where it can; making a
 * block's pages its own (owned) or the pool's again; and its new code
 * visible to every CPU's instruction fetch, pages 0 for code already at the
 * point of coherency. */
extern const unsigned vm_large_pages;
void vm_arch_shared_own(uintptr_t base, unsigned pages, bool owned);
void vm_arch_shared_publish(uintptr_t base, unsigned pages);
bool vm_create(struct vm_space *space);
void vm_destroy(struct vm_space *space);
/* One page, committed at once: a program's image and what else is loaded
 * before the process runs. */
bool vm_map(struct vm_space *space, user_ptr address, unsigned permissions);
/* Mapped: committed, or lazy. */
bool vm_mapped(const struct vm_space *space, user_ptr address);
bool vm_protect(struct vm_space *space, user_ptr address, unsigned permissions);
/* Discards a page's contents: it is lazy again, its memory back in the pool. */
bool vm_clear(struct vm_space *space, user_ptr address);
/* A translation fault at address, on any CPU: commits a lazy page. True if
 * the address is mapped now and the access may be tried again. */
bool vm_fault(struct vm_space *space, user_ptr address);
/* Whether the process may access address so, without committing it. */
bool vm_allows(const struct vm_space *space, user_ptr address, unsigned permissions);
/* The kernel's pointer to a byte the process may access so, its lazy page
 * committed; 0 if it may not, or no page is left. Any CPU. */
void *vm_resolve(const struct vm_space *space, user_ptr address, unsigned permissions);

/* Validate the complete range before an operation consumes or modifies it,
 * committing its pages. The caller must prevent its address space from
 * changing until it finishes. */
static inline bool vm_accessible(const struct vm_space *space, user_ptr address, size_t size,
                                 unsigned permissions) {
    if (size && size - 1 > (user_ptr)-1 - address) return false;
    for (size_t offset = 0; offset < size;) {
        if (!vm_resolve(space, address + (user_ptr)offset, permissions)) return false;
        size_t n = PAGE_SIZE - ((address + offset) & (PAGE_SIZE - 1));
        offset += n < size - offset ? n : size - offset;
    }
    return true;
}

bool vm_copy_from_user(const struct vm_space *space, void *out, user_ptr address, size_t size);
bool vm_copy_to_user(const struct vm_space *space, user_ptr address, const void *data, size_t size);
/* vm_reserve maps count lazy pages at address, all free, with permissions
 * (0: none), without a thread's quiescence; vm_reserve_range places them at
 * the first free run in [lower, upper), in the heap or the JIT window, that
 * starts at a multiple of alignment pages (a power of two). vm_release
 * unmaps count pages of the heap or the JIT window, all mapped and the
 * process's own, and advances the epoch once.
 * A big unmapping goes in steps, a slice of pages per kernel loop turn
 * (kernel/protection/process.c): vm_unmap_begin, with the space quiescent,
 * replaces the entries with ones that fault and keep their pages'
 * addresses, and advances the epoch; vm_unmap_page then frees each page,
 * and vm_unmap_end, quiescent again since CPUs may hold walks through them,
 * the emptied tables. */
bool vm_reserve(struct vm_space *space, user_ptr address, unsigned count, unsigned permissions);
user_ptr vm_reserve_range(struct vm_space *space, unsigned count, unsigned alignment,
                          user_ptr lower, user_ptr upper, unsigned permissions);
bool vm_release(struct vm_space *space, user_ptr address, unsigned count);
/* ARM32: count physically contiguous pages from physical, a GPU buffer
 * (kernel/protection/gpu_adreno.c), read-write, and the page guard after
 * them, read-only, mapped uncached at a free run of the heap, which is
 * returned (0: none). They stay the kernel's: never counted, freed,
 * released, protected or cleared through the process, and vm_destroy leaves
 * them. vm_unmap_device takes the same mapping, guard and all, out while the
 * process runs, every CPU's TLB entries with it, under the ranges lock that a
 * kernel copy into such a page holds (vm_copy_to_user); its tables stay
 * until vm_destroy. */
user_ptr vm_map_device(struct vm_space *space, uintptr_t physical, unsigned count, uintptr_t guard);
void vm_unmap_device(struct vm_space *space, user_ptr address, unsigned count);
/* x64: count arbitrary physical pages, a GPU buffer (kernel/protection/
 * gpu_intel.c), read-write, no-execute, write-back (cache-coherent with
 * Intel LLC), mapped at a free run of the heap. vm_unmap_device_pages clears
 * the PTEs, invalidates CPU 0's TLB, advances the mapping epoch and returns
 * the new epoch; vm_tlb_quiescent reports when every online CPU has dropped
 * any translations from before that epoch so the physical pages may be freed. */
user_ptr vm_map_device_pages(struct vm_space *space, const uintptr_t *physical, unsigned count);
uint64_t vm_unmap_device_pages(struct vm_space *space, user_ptr address, unsigned count);
bool vm_tlb_quiescent(uint64_t target_epoch);
bool vm_unmap_begin(struct vm_space *space, user_ptr address, unsigned count);
void vm_unmap_page(struct vm_space *space, user_ptr address);
void vm_unmap_end(struct vm_space *space, user_ptr address, unsigned count);
/* User slices: enter flushes only when asked; leave never flushes. */
uint64_t vm_epoch(void);
void vm_enter(const struct vm_space *space, bool flush);
void vm_leave(void);
#endif
