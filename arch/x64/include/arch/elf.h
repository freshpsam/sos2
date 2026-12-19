#ifndef SOS2_ARCH_ELF_H
#define SOS2_ARCH_ELF_H
#include "boot/elf.h"

/* Static x64 executables: ELF64, little-endian, EM_X86_64. */
#define ELF_IDENT   ELF64_IDENT
#define ELF_MACHINE 62

typedef struct elf64_header elf_header;
typedef struct elf64_program_header elf_program_header;
#endif
