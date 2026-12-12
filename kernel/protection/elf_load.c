#include "elf_load.h"
#include "platform.h"
#include "kernel_io.h"
#include "arch/context.h"
#include "arch/elf.h"

/* Every page process runs the same immutable engine image, and every process
 * maps the same GL library. Their read-only segments (code and constants)
 * are mapped from the resources where the packager aligned them for
 * sections (tools/runtime_bundle.py); else such segments are loaded once
 * into their shared block, which each Open with no other user copies again
 * (0.4 s for 70 MiB on the Nexus 5). Apps load private copies, so an app
 * opened first cannot take the engine's block. */
static struct share {
    const void *image;
    size_t size;
    uint32_t first[8]; /* Each segment's first page in the block */
} shares[VM_SHARED_BLOCKS];

static bool share_segments(unsigned block, const void *image, size_t size,
                           const elf_program_header *headers, unsigned count) {
    struct share *share = &shares[block];
    if (vm_shared_active(block)) return share->image == image && share->size == size;
    unsigned pages = 0, segments = 0;
    const elf_program_header *only = 0;
    for (unsigned i = 0; i < count; ++i) {
        const elf_program_header *p = &headers[i];
        if (p->type != 1 || (p->flags & 2)) continue;
        share->first[i] = pages;
        pages += (p->memsz + PAGE_SIZE - 1) / PAGE_SIZE;
        only = p;
        ++segments;
    }
    if (!pages) return false;
    if (segments == 1 && only->filesz == only->memsz &&
        vm_shared_adopt(block, (const unsigned char *)image + only->offset, pages)) {
        share->image = image;
        share->size = size;
        return true;
    }
    unsigned char *data = vm_shared_create(block, pages);
    if (!data) return false; /* No contiguous block: load private copies. */
    for (unsigned i = 0; i < count; ++i) {
        const elf_program_header *p = &headers[i];
        if (p->type != 1 || (p->flags & 2)) continue;
        /* The block is zeroed; copy file bytes in 64 KiB steps between polls. */
        for (user_ptr offset = 0; offset < p->filesz; offset += 0x10000) {
            size_t n = p->filesz - offset;
            if (n > 0x10000) n = 0x10000;
            memcpy(data + (size_t)share->first[i] * PAGE_SIZE + offset,
                   (const unsigned char *)image + p->offset + offset, n);
            kernel_io_wait();
        }
    }
    vm_shared_publish(block);
    share->image = image;
    share->size = size;
    return true;
}

static bool memory_read(const void *image, size_t offset, void *out, size_t size) {
    memcpy(out, (const unsigned char *)image + offset, size);
    return true;
}

static bool load_segments(struct vm_space *space, const void *image, elf_reader read, size_t size,
                          const elf_program_header *headers, unsigned count,
                          enum elf_kind kind) {
    unsigned block = kind == ELF_LIBRARY ? VM_SHARED_LIBRARY : VM_SHARED_ENGINE;
    bool share = kind != ELF_APP && share_segments(block, image, size, headers, count);
    for (unsigned i = 0; i < count; ++i) {
        const elf_program_header *p = &headers[i];
        if (p->type != 1) continue;
        unsigned permissions =
            VM_READ | ((p->flags & 2) ? VM_WRITE : 0) | ((p->flags & 1) ? VM_EXEC : 0);
        if (share && !(p->flags & 2)) {
            unsigned pages = (unsigned)((p->memsz + PAGE_SIZE - 1) / PAGE_SIZE);
            for (unsigned done = 0, yielded = 0; done < pages;) {
                unsigned n =
                    vm_map_shared(space, block, p->vaddr + (user_ptr)done * PAGE_SIZE,
                                  shares[block].first[i] + done, pages - done, permissions);
                if (!n) return false;
                done += n;
                if (done - yielded >= 256) { /* About a table's entries */
                    yielded = done;
                    kernel_io_wait();
                }
            }
            continue;
        }
        for (user_ptr offset = 0; offset < p->memsz; offset += PAGE_SIZE) {
            /* Zeroed data past the file's bytes takes its pages as the
             * process first touches them. */
            if (offset >= p->filesz && !(permissions & VM_EXEC)) {
                unsigned rest = (unsigned)((p->memsz - offset + PAGE_SIZE - 1) / PAGE_SIZE);
                if (!vm_reserve(space, p->vaddr + offset, rest, permissions)) return false;
                break;
            }
            /* Populate through the cached supervisor alias before publishing
             * executable permissions. vm_protect cleans the completed code to
             * the point of coherency; an I-cache invalidation alone cannot
             * make dirty data-cache lines visible to instruction fetch. */
            if (!vm_map(space, p->vaddr + offset, permissions & ~VM_EXEC)) return false;
            if (offset < p->filesz) {
                size_t n = p->filesz - offset;
                if (n > PAGE_SIZE) n = PAGE_SIZE;
                void *dest = vm_resolve(space, p->vaddr + offset, VM_READ);
                if (!dest || !read(image, p->offset + offset, dest, n))
                    return false;
            }
            if ((permissions & VM_EXEC) && !vm_protect(space, p->vaddr + offset, permissions))
                return false;
            /* Open runs on the service worker. Bound copying between desktop
             * polls. At boot this is a no-op; the process has no thread to
             * run until loading finishes. */
            if ((offset & 0xffffu) == 0xf000u) kernel_io_wait();
        }
    }
    return true;
}

/* The whole image, validated before any segment is allocated or copied:
 * its segments inside base to end. */
static bool parse(const void *image, elf_reader read, size_t size, elf_header *out,
                  elf_program_header headers[8], user_ptr base, user_ptr end) {
    elf_header h;
    if (!image || size < sizeof(h) || !read(image, 0, &h, sizeof(h))) return false;
    if (memcmp(h.ident, ELF_IDENT, 7) || h.type != 2 || h.machine != ELF_MACHINE ||
        h.version != 1 || h.ehsize != sizeof(h) || h.phentsize != sizeof(elf_program_header) ||
        !h.phnum || h.phnum > 8 || h.phoff > size ||
        h.phnum > (size - h.phoff) / sizeof(elf_program_header) ||
        !arch_user_entry_valid(h.entry))
        return false;
    if (!read(image, h.phoff, headers, h.phnum * sizeof(headers[0]))) return false;
    bool executable_entry = false;
    for (unsigned i = 0; i < h.phnum; ++i) {
        const elf_program_header *p = &headers[i];
        if (p->type != 1) {
            if (p->type == 2 || p->type == 3) return false;
            continue;
        }
        bool inside = p->vaddr >= base && p->vaddr < end && p->memsz <= end - p->vaddr;
        if (!p->memsz || p->filesz > p->memsz || p->offset > size || p->filesz > size - p->offset ||
            !inside || (p->vaddr & (PAGE_SIZE - 1)) || p->align != PAGE_SIZE ||
            (p->offset & (PAGE_SIZE - 1)) || !(p->flags & 4) || (p->flags & ~7u) ||
            ((p->flags & 3) == 3))
            return false;
        user_ptr last = (p->vaddr + p->memsz + PAGE_SIZE - 1) & ~(user_ptr)(PAGE_SIZE - 1);
        for (unsigned j = 0; j < i; ++j) {
            const elf_program_header *q = &headers[j];
            if (q->type == 1 && p->vaddr < q->vaddr + q->memsz && q->vaddr < last) return false;
        }
        if ((p->flags & 1) && h.entry >= p->vaddr && h.entry - p->vaddr < p->filesz)
            executable_entry = true;
    }
    *out = h;
    return executable_entry;
}

bool elf_valid(const void *image, size_t size) {
    return elf_file_app(image, memory_read, size, 0, 0);
}

bool elf_file_app(const void *source, elf_reader read, size_t size, struct vm_space *space,
                  user_ptr *entry) {
    elf_header h;
    elf_program_header headers[8];
    if (!parse(source, read, size, &h, headers, USER_IMAGE_BASE, USER_IMAGE_END)) return false;
    if (!space) return true;
    if (!load_segments(space, source, read, size, headers, h.phnum, ELF_APP)) return false;
    *entry = h.entry;
    return true;
}

bool elf_load(struct vm_space *space, const void *image, size_t size, enum elf_kind kind,
              user_ptr *entry) {
    elf_header h;
    elf_program_header headers[8];
    bool library = kind == ELF_LIBRARY;
    if (!parse(image, memory_read, size, &h, headers, library ? USER_LIBRARY_BASE : USER_IMAGE_BASE,
               library ? USER_LIBRARY_END : USER_IMAGE_END))
        return false;
    if (!load_segments(space, image, memory_read, size, headers, h.phnum, kind)) {
        vm_shared_trim(); /* A block created here that nothing maps yet. */
        return false;
    }
    *entry = h.entry;
    return true;
}
