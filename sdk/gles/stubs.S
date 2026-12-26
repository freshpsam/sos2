/* A jump through a table for each function X() of a list, which engine/gles.py
 * writes: in the library, for what it calls in the program (imports.list),
 * through the table its start takes (library.c); in libgles, for every EGL 1.5
 * and OpenGL ES 3.2 function, through the table that gles.c fills. */
    .set offset, 0
    .macro stub name, table
    .section .text.\name, "ax", %progbits
    .global \name
    .type \name, %function
#if defined(__arm__)
    .arm
    .p2align 2
\name:
    ldr ip, 1f
    ldr pc, [ip, #offset]
1:  .word \table
#elif defined(__aarch64__)
    .p2align 2
\name:
    adrp x16, \table
    add x16, x16, :lo12:\table
    ldr x16, [x16, #offset]
    br x16
#elif defined(__x86_64__)
\name:
    jmp *\table+offset(%rip)
#else
\name:
    jmp *\table+offset
#endif
    .set offset, offset + __SIZEOF_POINTER__
    .endm

#ifdef SOS2_LIBRARY
#define X(name) stub name, sos2_library_imports
#include "imports.inc"
#else
#define X(name) stub name, sos2_gles_functions
#include "functions.inc"
#undef X

/* The library's imports: the program's functions. */
    .section .rodata.sos2_gles_imports, "a", %progbits
    .p2align 3
    .global sos2_gles_imports
sos2_gles_imports:
#ifdef __LP64__
#define X(name) .quad name
#else
#define X(name) .long name
#endif
#include "imports.inc"
#endif
    .section .note.GNU-stack, "", %progbits
