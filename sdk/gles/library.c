/* The system's GL library, /lib/gles: Mesa's EGL and OpenGL ES with
 * their Gallium drivers (engine/mesa.py), linked at USER_LIBRARY_BASE
 * (sdk/include/user_abi.h) by engine/gles.py. The
 * kernel maps it into every program: its code is shared, its data each
 * process's own. Programs reach it through libgles (gles.c), which starts it
 * and looks up its functions by name.
 *
 * The library owns no process state. What keeps state for the process or a
 * thread (memory, errno, stdio, files and devices, threads, the environment)
 * is the program's, reached through the import table the program passes to
 * start (imports.list, stubs.S); what keeps none
 * (strings, numbers, math, libgcc) is linked in privately. This file holds
 * the header, start, and the few runtime pieces the library defines itself. */
#include "runtime/library.h"
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <reent.h>
#include <unistd.h>

/* The program's functions (imports.list), which stubs.S jumps through. */
enum {
    IMPORTS = 0
#define X(name) +1
#include "imports.inc"
};
const void *sos2_library_imports[IMPORTS];

extern char __library_tls_start[], __library_tls_end[];
extern void (*__library_init_array_start[])(void), (*__library_init_array_end[])(void);
/* Mesa's (src/egl/main/eglapi.c), which returns a function pointer. */
extern void *eglGetProcAddress(const char *name);

/* library_cxx.cpp's lock for C++ static guards. */
void sos2_library_guards(void);

static void start(const void *const *imports) {
    memcpy(sos2_library_imports, imports, sizeof(sos2_library_imports));
    sos2_library_guards();
    for (void (**f)(void) = __library_init_array_start; f < __library_init_array_end; ++f) (*f)();
}

/* The library's entry point (library.ld). */
__attribute__((section(".sos2.library"), used)) const struct sos2_library sos2_library_header = {
    .magic = SOS2_LIBRARY_MAGIC,
    .abi = USER_ABI_VERSION,
    .imports = IMPORTS,
    .tls = __library_tls_start,
    .tls_end = __library_tls_end,
    .start = start,
    .get_proc_address = eglGetProcAddress,
};

/* Its own __dso_handle, for the C++ objects that name it. */
void *__dso_handle = &__dso_handle;

/* Newlib's reentrant allocation entry points, which the string and number
 * functions linked in privately call, use the program's allocator. */
void *_malloc_r(struct _reent *, size_t size) { return malloc(size); }

void *_calloc_r(struct _reent *, size_t count, size_t size) { return calloc(count, size); }

void *_realloc_r(struct _reent *, void *pointer, size_t size) { return realloc(pointer, size); }

void _free_r(struct _reent *, void *pointer) { free(pointer); }

void *_memalign_r(struct _reent *, size_t alignment, size_t size) {
    void *pointer;
    return posix_memalign(&pointer, alignment < sizeof(void *) ? sizeof(void *) : alignment, size)
               ? NULL
               : pointer;
}

/* Destructors at exit would only tear down what the process's end frees. */
int atexit(void (*)(void)) { return 0; }

int __cxa_atexit(void (*)(void *), void *, void *) { return 0; }

int __aeabi_atexit(void *, void (*)(void *), void *) { return 0; }

int getpagesize(void) { return sysconf(_SC_PAGESIZE); }

/* Freedreno's command-stream dumps (FD_RD_DUMP), which write gzip files:
 * not available, so asking for one gives none. */
void *gzopen(const char *, const char *) { return NULL; }

int gzwrite(void *, const void *, unsigned) { return 0; }

int gzflush(void *, int) { return -2; /* Z_STREAM_ERROR */ }

int gzclose(void *) { return -2; }

const char *gzerror(void *, int *error) {
    if (error) *error = -2;
    return "no gzip";
}

#ifdef __arm__
/* The EABI's unwinding personalities, which frames' unwind entries name:
 * nothing unwinds through the library, and these keep libgcc's unwinder,
 * and the exception index it reads, out of it. */
void __aeabi_unwind_cpp_pr0(void) { abort(); }

void __aeabi_unwind_cpp_pr1(void) { abort(); }

void __aeabi_unwind_cpp_pr2(void) { abort(); }
#endif
