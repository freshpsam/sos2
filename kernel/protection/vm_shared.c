#include "vm.h"
#include "kernel_io.h"
#include "page_alloc.h"
#include "platform.h"
#include "runtime_files.h"

/* The shared blocks (include/vm.h): the engine's and the GL library's. The
 * architecture's page tables map them (vm_map_shared) and leave their pages
 * alone when a space goes (vm_shared_page). Only the service worker creates,
 * maps and frees them: spawns and the reaper run there one at a time. */
static struct shared_block {
    uintptr_t base;
    unsigned pages, users;
    bool adopted; /* The resources' own pages */
} blocks[VM_SHARED_BLOCKS];

bool vm_shared_page(uintptr_t physical) {
    for (unsigned i = 0; i < VM_SHARED_BLOCKS; ++i) {
        const struct shared_block *b = &blocks[i];
        if (b->pages && physical - b->base < (uintptr_t)b->pages * PAGE_SIZE) return true;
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
    return data;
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
    /* The resources reached the point of coherency as they arrived. */
    vm_arch_shared_publish(base, 0);
    return true;
}

bool vm_shared_active(unsigned block) { return blocks[block].pages != 0; }

void vm_shared_trim(void) {
    for (unsigned i = 0; i < VM_SHARED_BLOCKS; ++i) {
        struct shared_block *b = &blocks[i];
        if (!b->pages || b->users) continue;
        if (!b->adopted) {
            vm_arch_shared_own(b->base, b->pages, false);
            if (!pages_free((void *)b->base, b->pages)) panic("shared block ownership corrupt");
        }
        *b = (struct shared_block){0};
    }
}

bool vm_shared_range(unsigned block, unsigned page, unsigned count, uintptr_t *physical) {
    const struct shared_block *b = &blocks[block];
    if (!count || page >= b->pages || count > b->pages - page) return false;
    *physical = b->base + (uintptr_t)page * PAGE_SIZE;
    return true;
}

void vm_shared_use(struct vm_space *space, unsigned block) {
    if (space->shared & 1u << block) return;
    space->shared |= 1u << block;
    ++blocks[block].users;
}

void vm_shared_release(struct vm_space *space) {
    if (!space->shared) return;
    for (unsigned i = 0; i < VM_SHARED_BLOCKS; ++i) {
        if (!(space->shared & 1u << i)) continue;
        if (!blocks[i].users) panic("shared page block reference count");
        --blocks[i].users;
    }
    space->shared = 0;
    vm_shared_trim();
}
