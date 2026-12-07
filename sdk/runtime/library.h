#ifndef SOS2_RUNTIME_LIBRARY_H
#define SOS2_RUNTIME_LIBRARY_H
/* The header that starts the system's GL library, /lib/sos2-gles
 * (sdk/gles/library.c), which the kernel maps into every program and names
 * in the start block (include/user_abi.h): the library's entry point. The SDK's runtime copies its
 * thread-local template into each thread (threads.c), and libgles
 * (sdk/gles/gles.c) starts it and looks up its functions. */
#include <stdint.h>
#include <string.h>
#include <user_abi.h>

#define SOS2_LIBRARY_MAGIC "SOS2GLES"

struct sos2_library {
    char magic[8] __attribute__((nonstring)); /* SOS2_LIBRARY_MAGIC, without its NUL */
    uint32_t abi;                             /* the USER_ABI_VERSION it was built for */
    uint32_t imports; /* the entries its import table holds (sdk/gles/imports.list) */
    /* Its thread-local template, tls to tls_end: the first bytes of its
     * USER_TLS_LIBRARY; the rest start zeroed. */
    const char *tls, *tls_end;
    /* Run once, before the program's constructors: takes the table of the
     * program's functions the library calls (memory, files, threads...) and
     * runs the library's own constructors. */
    void (*start)(const void *const *imports);
    /* eglGetProcAddress: every EGL and OpenGL ES function, by name. */
    void *(*get_proc_address)(const char *name);
};

/* The library the start block names, if it is one built for this ABI. */
static inline const struct sos2_library *sos2_library_find(const struct user_start *start) {
    const struct sos2_library *library = (const struct sos2_library *)(uintptr_t)start->library;
    if (!library || memcmp(library->magic, SOS2_LIBRARY_MAGIC, 8) ||
        library->abi != USER_ABI_VERSION)
        return 0;
    return library;
}
#endif
