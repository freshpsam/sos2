#ifndef SOS2_VM_H
#define SOS2_VM_H
#include "boot/devices.h"
#include "page_alloc.h"
#include "user_abi.h"
#include "arch/cpu.h"
#include "spinlock.h"

enum vm_permission { VM_READ = 1, VM_WRITE = 2, VM_EXEC = 4 };

/* What first-fit searches in the heap or the JIT window found: no free run of
 * count pages or more starts at a multiple of alignment pages between the
 * range's start and address. Mapping keeps that true and unmapping lowers it
 * (vm_room_freed), so a search for count pages starts at address instead of
 * walking every mapped page's table entries (uncached) from the start, as
 * JavaScriptCore's per-block mappings would otherwise make every search do. */
struct range_hint {
    user_ptr address;
    unsigned count; /* 0: unused */
    unsigned alignment;
};
enum { RANGE_HINTS = 4 };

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
 * the process on any CPU.
 * writable_code: the space has had pages writable and executable at once,
 * the engine's JIT window, and keeps the mark. ARM32 runs every other space
 * with SCTLR.WXN, under which such pages cannot be fetched (arch/arm32/mmu.c). */
struct vm_space {
    pte_t *root;
    bool writable_code;
    unsigned mapped_pages; /* Private pages committed; shared pages are not owned. */
    uint64_t shared;       /* A bit for each shared block it maps (one reference each). */
    struct spinlock ranges, lock;
    struct range_hint hints[2][RANGE_HINTS]; /* The heap's, then the JIT window's */
    unsigned next_hint[2];
};

bool vm_init(const struct platform_devices *devices);
bool vm_secondary_init(void); /* ARM: another CPU's translation, from arm_cpu_secondary */
/* Supervisor-only, cached CPU buffers. Never hand these pages to DMA. The
 * caller must quiesce all users before free. */
void *vm_cpu_alloc(unsigned count);
void vm_cpu_free(void *buffer, unsigned count);

/* Immutable blocks of read-only pages, each shared by every address space
 * that maps it and freed with its last user: the engine's code and read-only
 * data, which every page runs, and the GL library's (/lib/gles), which pages
 * and apps map. Create, fill through the returned cached pointer, publish,
 * then map pages read-only. Shared pages cannot be unmapped, protected or
 * cleared. */
enum { VM_SHARED_ENGINE, VM_SHARED_LIBRARY, VM_SHARED_SURFACES, VM_SHARED_BLOCKS = 64 };

void *vm_shared_create(unsigned block, unsigned pages);
void vm_shared_publish(unsigned block);
/* Page surfaces (kernel/desktop/page_host.c), the other blocks: each the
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
/* The physical address of count of a block's pages from page; false if it has
 * fewer. */
bool vm_shared_range(unsigned block, unsigned page, unsigned count, uintptr_t *physical);
/* Maps count of a block's pages from page at address, in 1 MiB sections (2 MiB
 * blocks elsewhere) where address and block line up, yielding to the desktop
 * (kernel_io_wait) about a table's entries at a time; false if any is not
 * mapped. The block stays until the space goes. */
bool vm_map_shared(struct vm_space *space, unsigned block, user_ptr address, unsigned page,
                   unsigned count, unsigned permissions);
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
/* Makes what the process wrote in [address, address + size), which lies in
 * the JIT window, the code that every CPU fetches there: the lines of its
 * committed pages cleaned to where instruction fetches read them, then every
 * CPU's instruction cache and branch predictor invalidated. On the CPU of a
 * thread of the process, where the pages stay while it runs
 * (needs_quiescence). */
void vm_code_sync(const struct vm_space *space, user_ptr address, size_t size);
/* A fault at an instruction, on the CPU of a thread of the process. True if
 * the space has writable code that this CPU would not fetch until now
 * (ARM32's WXN, arch/arm32/mmu.c): the instruction may be tried again. */
bool vm_code_fault(const struct vm_space *space);
/* vm_reserve maps count lazy pages at address, all free, with permissions
 * (0: none), without a thread's quiescence; vm_place places them, on any
 * CPU, at the first free run in [lower, upper), in the heap or the JIT
 * window, that starts at a multiple of alignment pages (a power of two), or
 * returns 0. vm_release unmaps count pages of the heap or the JIT window,
 * all mapped and the process's own, and advances the epoch once.
 * A big unmapping goes in steps, a slice of pages per kernel loop turn
 * (kernel/process/process.c): vm_unmap_begin, with the space quiescent,
 * replaces the entries with ones that fault and keep their pages'
 * addresses, and advances the epoch; vm_unmap_page then frees each page,
 * and vm_unmap_end, quiescent again since CPUs may hold walks through them,
 * the emptied tables. */
bool vm_reserve(struct vm_space *space, user_ptr address, unsigned count, unsigned permissions);
user_ptr vm_place(struct vm_space *space, unsigned count, unsigned alignment, user_ptr lower,
                  user_ptr upper, unsigned permissions);
bool vm_release(struct vm_space *space, user_ptr address, unsigned count);
/* ARM32: count physically contiguous pages from physical, a GPU buffer
 * (kernel/gpu/adreno.c), read-write, and the page guard after
 * them, read-only, mapped uncached at a free run of the heap, which is
 * returned (0: none). They stay the kernel's: never counted, freed,
 * released, protected or cleared through the process, and vm_destroy leaves
 * them. vm_unmap_device takes the same mapping, guard and all, out while the
 * process runs, every CPU's TLB entries with it, under the ranges lock that a
 * kernel copy into such a page holds (vm_copy_to_user); its tables stay
 * until vm_destroy. */
user_ptr vm_map_device(struct vm_space *space, uintptr_t physical, unsigned count, uintptr_t guard);
void vm_unmap_device(struct vm_space *space, user_ptr address, unsigned count);
/* x64: count arbitrary physical pages, a GPU buffer (kernel/gpu/intel.c),
 * read-write, no-execute, write-back (cache-coherent with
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
/* For the architecture's device mappings: a free run of count pages of the
 * heap, their tables made, for a caller that holds the ranges lock, or 0; an
 * address's entry, or 0 if no table holds it (make: a new one then does);
 * and, after a mapping is taken out, vm_place told of the room from address
 * on, under that lock, and the epoch advanced. */
user_ptr vm_device_range(struct vm_space *space, unsigned count);
pte_t *vm_entry(const struct vm_space *space, user_ptr address, bool make);
void vm_room_freed(struct vm_space *space, user_ptr address);
void vm_epoch_advance(void);
/* User slices. ARM drops what the CPU holds of user memory, its translations,
 * instructions and branch history, only when enter is asked to flush; x86
 * drops its translations at every enter and leave. */
uint64_t vm_epoch(void);
void vm_enter(const struct vm_space *space, bool flush);
void vm_leave(void);
#endif
