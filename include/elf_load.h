#ifndef SOS2_ELF_LOAD_H
#define SOS2_ELF_LOAD_H
#include "vm.h"

/* Loads a bounded static executable (ELF32 on ARM32 and x86, ELF64
 * elsewhere) into an otherwise empty part of a space: an app, as private
 * copies, or the engine, which every page runs, or the GL library
 * (/lib/sos2-gles, sdk/gles), which every process maps, their read-only
 * segments from their shared blocks. The library goes in USER_LIBRARY_BASE
 * to USER_LIBRARY_END, the others in USER_IMAGE_BASE to USER_IMAGE_END. */
enum elf_kind { ELF_APP, ELF_ENGINE, ELF_LIBRARY };

bool elf_load(struct vm_space *space, const void *image, size_t size, enum elf_kind kind,
              user_ptr *entry);
/* Whether elf_load would accept the image, checked without loading it. */
bool elf_valid(const void *image, size_t size);
typedef bool (*elf_reader)(const void *source, size_t offset, void *out, size_t size);
/* A file-backed app. A NULL space validates just the headers. */
bool elf_file_app(const void *source, elf_reader read, size_t size, struct vm_space *space,
                  user_ptr *entry);
#endif
