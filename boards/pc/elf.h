#ifndef SOS2_PC_ELF_H
#define SOS2_PC_ELF_H
#include <stdbool.h>
#include <stddef.h>
#include "sos2/elf.h"

struct pc_elf_layout {
    struct elf64_header header;
    uint64_t low, high;
};

/* The loader reads from contiguous memory. Update reads the staged
 * image from cache. All offsets passed to read are checked below. */
typedef bool (*pc_elf_read)(const void *source, uint64_t offset, void *out, size_t bytes);

static inline bool pc_elf_read_memory(const void *source, uint64_t offset, void *out,
                                      size_t bytes) {
    __builtin_memcpy(out, (const unsigned char *)source + offset, bytes);
    return true;
}

static inline const char *pc_elf_check(const void *source, uint64_t size, pc_elf_read read,
                                       struct pc_elf_layout *layout) {
    static const char unknown[] = "the kernel is not an x64 executable";
    static const char invalid[] = "the kernel's segments are invalid";
    struct elf64_header *e = &layout->header;
    if (size < sizeof(*e)) return unknown;
    if (!read(source, 0, e, sizeof(*e))) return unknown;
    if (__builtin_memcmp(e->ident, ELF64_IDENT, 7) || e->type != 2 || e->machine != 62 ||
        e->version != 1 || e->ehsize != sizeof(*e) ||
        e->phentsize != sizeof(struct elf64_program_header) || !e->phnum || e->phoff > size ||
        e->phnum * sizeof(struct elf64_program_header) > size - e->phoff)
        return unknown;

    layout->low = UINT64_MAX;
    layout->high = 0;
    const uint64_t floor = 0x100000ull; /* above low legacy memory */
    const uint64_t limit = 1ull << 31;  /* identity-mapped kernel below 2 GiB */
    uint64_t starts[16], ends[16];
    unsigned loads = 0;
    bool executable_entry = false;
    for (unsigned i = 0; i < e->phnum; ++i) {
        struct elf64_program_header p;
        if (!read(source, e->phoff + i * sizeof(p), &p, sizeof(p))) return invalid;
        if (p.type == 2 || p.type == 3) return unknown; /* no dynamic loader */
        if (p.type != 1) continue;
        if (p.filesz > p.memsz) return invalid;
        if (!p.memsz) continue;
        if (p.offset > size || p.filesz > size - p.offset || p.vaddr != p.paddr ||
            p.paddr < floor || p.paddr >= limit || p.memsz > limit - p.paddr ||
            loads == sizeof(starts) / sizeof(starts[0]))
            return invalid;
        uint64_t seg_end = p.paddr + p.memsz;
        for (unsigned j = 0; j < loads; ++j)
            if (p.paddr < ends[j] && starts[j] < seg_end) return invalid;
        starts[loads] = p.paddr;
        ends[loads] = seg_end;
        ++loads;
        if (p.paddr < layout->low) layout->low = p.paddr;
        if (seg_end > layout->high) layout->high = seg_end;
        if ((p.flags & 1) && e->entry >= p.paddr && e->entry - p.paddr < p.filesz)
            executable_entry = true;
    }
    return executable_entry ? NULL : "the kernel has no entry";
}
#endif
