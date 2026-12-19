#ifndef SOS2_ARCH_ELF_H
#define SOS2_ARCH_ELF_H
#include "boot/elf.h"

/* Static x86 executables: ELF32, little-endian, EM_386. */
#define ELF_IDENT   ELF32_IDENT
#define ELF_MACHINE 3

typedef struct elf32_header elf_header;
typedef struct elf32_program_header elf_program_header;
#endif
