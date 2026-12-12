#ifndef SOS2_BOOT_ELF_H
#define SOS2_BOOT_ELF_H
#include <stdint.h>

/* Little-endian ELF file and program header layouts used by the loaders. */
#define ELF32_IDENT "\177ELF\1\1\1"
#define ELF64_IDENT "\177ELF\2\1\1"

struct elf32_header {
    unsigned char ident[16];
    uint16_t type, machine;
    uint32_t version, entry, phoff, shoff, flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};

struct elf32_program_header {
    uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align;
};

_Static_assert(sizeof(struct elf32_header) == 52, "ELF32 header");
_Static_assert(sizeof(struct elf32_program_header) == 32, "ELF32 segment");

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
_Static_assert(sizeof(struct elf64_program_header) == 56, "ELF64 segment");
#endif
