#ifndef SOS2_ELF_LOAD_H
#define SOS2_ELF_LOAD_H
#include "memory/vm.h"

/* Loads a bounded static executable (ELF32 on ARM32 and x86, ELF64
 * elsewhere) into an otherwise empty part of a space: an app, as private
 * copies, or the engine, which every page runs, or the GL library
 * (/lib/gles, sdk/gles), which every process maps, their read-only
 * segments from their shared blocks. The library goes in USER_LIBRARY_BASE
 * to USER_LIBRARY_END, the others in USER_IMAGE_BASE to USER_IMAGE_END. */
enum elf_kind { ELF_APP, ELF_ENGINE, ELF_LIBRARY };

/* Reads size bytes of the image at offset: elf_memory's lies in memory, as
 * the engine and the library must for their shared blocks. */
typedef bool (*elf_reader)(const void *source, size_t offset, void *out, size_t size);
bool elf_memory(const void *image, size_t offset, void *out, size_t size);
/* Without a space only checks the headers. */
bool elf_load(struct vm_space *space, const void *source, elf_reader read, size_t size,
              enum elf_kind kind, user_ptr *entry);
#endif
