#ifndef SOS2_ARCH_ELF_H
#define SOS2_ARCH_ELF_H
#include "boot/elf.h"

/* Static arm64 executables: ELF64, little-endian, EM_AARCH64. */
#define ELF_IDENT   ELF64_IDENT
#define ELF_MACHINE 183

typedef struct elf64_header elf_header;
typedef struct elf64_program_header elf_program_header;
#endif
