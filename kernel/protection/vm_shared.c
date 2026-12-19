#include "vm.h"
#include "kernel_io.h"
#include "page_alloc.h"
#include "platform.h"
#include "runtime_files.h"

/* The shared blocks (include/vm.h): the engine's, the GL library's and the
 * page surfaces. The architecture's page tables map them (vm_map_shared) and
 * leave their pages alone when a space goes (vm_shared_page). The service
 * worker creates, maps and frees them: spawns and the reaper run there one at
 * a time. The desktop, between the worker's yields on the same CPU, holds a
 * surface it shows and frees one that neither it nor a space keeps. */
static struct shared_block {
    uintptr_t base;
    unsigned pages, users;
    bool adopted; /* The resources' own pages */
    bool held;    /* A surface the desktop shows */
} blocks[VM_SHARED_BLOCKS] __attribute__((section(".cpu_private")));
/* A bit for each block that has pages: a space's teardown asks about each of
 * its pages (vm_shared_page). Both are in cached memory: only CPUs read
 * them. */
static uint64_t active __attribute__((section(".cpu_private")));

bool vm_shared_page(uintptr_t physical) {
    for (uint64_t left = active; left; left &= left - 1) {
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
    unsigned char *data = pages_reserve(pages, vm_large_pages);
    if (!data) data = pages_reserve(pages, 1);
    if (!data) return 0;
    vm_arch_shared_own((uintptr_t)data, pages, true);
    for (unsigned i = 0; i < pages; ++i) {
        memset(data + (size_t)i * PAGE_SIZE, 0, PAGE_SIZE);
        if ((i & 15) == 15) kernel_io_wait();
    }
    blocks[block] = (struct shared_block){.base = (uintptr_t)data, .pages = pages};
    active |= UINT64_C(1) << block;
    return data;
}

/* A block's pages go back to the pool. Its entry goes first, so that a page
 * of it that the pool hands out again is never taken for a shared one. */
static void shared_free(struct shared_block *b) {
    struct shared_block gone = *b;
    active &= ~(UINT64_C(1) << (b - blocks));
    *b = (struct shared_block){0};
    if (gone.adopted) return;
    vm_arch_shared_own(gone.base, gone.pages, false);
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

void vm_shared_publish(unsigned block) {
    vm_arch_shared_publish(blocks[block].base, blocks[block].pages);
}

bool vm_shared_adopt(unsigned block, const void *data, unsigned pages) {
    uintptr_t base = (uintptr_t)data, start = runtime_files_base();
    uint32_t size = runtime_files_size();
    if (blocks[block].pages || !pages || !size ||
        (base & ((uintptr_t)vm_large_pages * PAGE_SIZE - 1)) || base < start ||
        base - start > size || pages > (size - (base - start)) / PAGE_SIZE)
        return false;
    blocks[block] = (struct shared_block){.base = base, .pages = pages, .adopted = true};
    active |= UINT64_C(1) << block;
    /* The resources reached the point of coherency as they arrived. */
    vm_arch_shared_publish(base, 0);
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

bool vm_map_shared_all(struct vm_space *space, unsigned block, user_ptr address, unsigned page,
                       unsigned count, unsigned permissions) {
    for (unsigned done = 0, yielded = 0; done < count;) {
        unsigned n = vm_map_shared(space, block, address + (user_ptr)done * PAGE_SIZE, page + done,
                                   count - done, permissions);
        if (!n) return false;
        done += n;
        if (done - yielded >= 256) { /* About a table's entries */
            yielded = done;
            kernel_io_wait();
        }
    }
    return true;
}

void vm_shared_use(struct vm_space *space, unsigned block) {
    if (space->shared & UINT64_C(1) << block) return;
    space->shared |= UINT64_C(1) << block;
    ++blocks[block].users;
}

void vm_shared_release(struct vm_space *space) {
    if (!space->shared) return;
    for (unsigned i = 0; i < VM_SHARED_BLOCKS; ++i) {
        if (!(space->shared & UINT64_C(1) << i)) continue;
        if (!blocks[i].users) panic("shared page block reference count");
        --blocks[i].users;
    }
    space->shared = 0;
    vm_shared_trim();
}
