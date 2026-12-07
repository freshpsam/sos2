/* The system's GL library, /lib/sos2-gles: Mesa's EGL and OpenGL ES with
 * their Gallium drivers (softpipe, and freedreno on ARM32), linked at
 * USER_LIBRARY_BASE (include/user_abi.h) by tools/build_native_gles.py. The
 * kernel maps it into every program: its code is shared, its data each
 * process's own. Programs reach it through libgles (gles.c), which starts it
 * and looks up its functions by name.
 *
 * The library owns no process state. What keeps state for the process or a
 * thread (memory, errno, stdio, files and devices, threads, the environment)
 * is the program's, reached through the import table the program passes to
 * start (imports.list, whose stubs the build generates); what keeps none
 * (strings, numbers, math, libgcc) is linked in privately. This file holds
 * the header, start, and the few runtime pieces the library defines itself. */
#include "../runtime/library.h"
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <reent.h>

/* The program's import table (imports.list), which the generated stubs jump
 * through. */
const void *sos2_library_imports[SOS2_LIBRARY_IMPORTS];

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

/* The library's entry point (tools/build_native_gles.py). */
__attribute__((section(".sos2.library"), used)) const struct sos2_library sos2_library_header = {
    .magic = SOS2_LIBRARY_MAGIC,
    .abi = USER_ABI_VERSION,
    .imports = SOS2_LIBRARY_IMPORTS, /* the build's count of imports.list */
    .tls = __library_tls_start,
    .tls_end = __library_tls_end,
    .start = start,
    .get_proc_address = eglGetProcAddress,
};

/* Its own __dso_handle, for the C++ objects that name it. */
void *__dso_handle = &__dso_handle;

/* Newlib's reentrant allocation entry points, which the string and number
 * functions linked in privately call, use the program's allocator. */
void *_malloc_r(struct _reent *r, size_t size) {
    (void)r;
    return malloc(size);
}

void *_calloc_r(struct _reent *r, size_t count, size_t size) {
    (void)r;
    return calloc(count, size);
}

void *_realloc_r(struct _reent *r, void *pointer, size_t size) {
    (void)r;
    return realloc(pointer, size);
}

void _free_r(struct _reent *r, void *pointer) {
    (void)r;
    free(pointer);
}

void *_memalign_r(struct _reent *r, size_t alignment, size_t size) {
    (void)r;
    void *pointer;
    return posix_memalign(&pointer, alignment < sizeof(void *) ? sizeof(void *) : alignment, size)
               ? NULL
               : pointer;
}

/* Destructors at exit would only tear down what the process's end frees. */
int atexit(void (*function)(void)) {
    (void)function;
    return 0;
}

int __cxa_atexit(void (*function)(void *), void *argument, void *dso) {
    (void)function, (void)argument, (void)dso;
    return 0;
}

int __aeabi_atexit(void *argument, void (*function)(void *), void *dso) {
    (void)function, (void)argument, (void)dso;
    return 0;
}

/* Freedreno's command-stream dumps (FD_RD_DUMP), which write gzip files:
 * not available, so asking for one gives none. */
void *gzopen(const char *path, const char *mode) {
    (void)path, (void)mode;
    return NULL;
}

int gzwrite(void *file, const void *buffer, unsigned length) {
    (void)file, (void)buffer, (void)length;
    return 0;
}

int gzflush(void *file, int flush) {
    (void)file, (void)flush;
    return -2; /* Z_STREAM_ERROR */
}

int gzclose(void *file) {
    (void)file;
    return -2;
}

const char *gzerror(void *file, int *error) {
    (void)file;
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
