#ifndef SOS2_PC_ELF_H
#define SOS2_PC_ELF_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The kernel, an x64 ELF64 executable. */
struct elf64_header {
    unsigned char ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};

struct elf64_program_header {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
};

_Static_assert(sizeof(struct elf64_header) == 64, "ELF64 header");
_Static_assert(sizeof(struct elf64_program_header) == 56, "ELF64 program header");

struct pc_elf_layout {
    struct elf64_header header;
    uint64_t low, high;
};

/* The loader reads from contiguous memory. The updater holds the image in
 * separate allocations. All offsets passed to read are checked below. */
typedef void (*pc_elf_read)(const void *source, uint64_t offset, void *out, size_t bytes);

static inline const char *pc_elf_check(const void *source, uint64_t size, pc_elf_read read,
                                       struct pc_elf_layout *layout) {
    static const char unknown[] = "the kernel is not an x64 executable";
    static const char invalid[] = "the kernel's segments are invalid";
    struct elf64_header *e = &layout->header;
    if (size < sizeof(*e)) return unknown;
    read(source, 0, e, sizeof(*e));
    if (__builtin_memcmp(e->ident, "\177ELF\2\1\1", 7) || e->type != 2 || e->machine != 62 ||
        e->version != 1 || e->ehsize != sizeof(*e) ||
        e->phentsize != sizeof(struct elf64_program_header) || !e->phnum || e->phoff > size ||
        e->phnum * sizeof(struct elf64_program_header) > size - e->phoff)
        return unknown;

    layout->low = UINT64_MAX;
    layout->high = 0;
    const uint64_t limit = 1ull << 31; /* identity-mapped kernel below 2 GiB */
    bool executable_entry = false;
    for (unsigned i = 0; i < e->phnum; ++i) {
        struct elf64_program_header p;
        read(source, e->phoff + i * sizeof(p), &p, sizeof(p));
        if (p.type == 2 || p.type == 3) return unknown; /* no dynamic loader */
        if (p.type != 1) continue;
        if (p.filesz > p.memsz) return invalid;
        if (!p.memsz) continue;
        if (p.offset > size || p.filesz > size - p.offset || p.vaddr != p.paddr ||
            p.paddr >= limit || p.memsz > limit - p.paddr)
            return invalid;
        if (p.paddr < layout->low) layout->low = p.paddr;
        if (p.paddr + p.memsz > layout->high) layout->high = p.paddr + p.memsz;
        if ((p.flags & 1) && e->entry >= p.paddr && e->entry - p.paddr < p.filesz)
            executable_entry = true;
    }
    return executable_entry ? NULL : "the kernel has no entry";
}
#endif
