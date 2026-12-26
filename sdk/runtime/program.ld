/* Every program's layout: a static executable in the image window of
 * sdk/include/user_abi.h. engine/sdk.py preprocesses it for the architecture. */
#include <user_abi.h>
ENTRY(_start)
PHDRS
{
    text PT_LOAD FLAGS(5);
    data PT_LOAD FLAGS(6);
    tls PT_TLS FLAGS(4);
}
SECTIONS
{
    . = USER_IMAGE_BASE;
    .text : {
        KEEP(*(.text._start))
        *(.text .text.*)
        *(.rodata .rodata.*)
    } :text
#ifdef __arm__
    .ARM.extab : { *(.ARM.extab* .gnu.linkonce.armextab.*) } :text
    .ARM.exidx : {
        __exidx_start = .;
        *(.ARM.exidx* .gnu.linkonce.armexidx.*)
        __exidx_end = .;
    } :text
#else
    /* Registered at startup (start.c); crtend.o's zero terminator replaced. */
    .eh_frame : {
        __eh_frame_start = .;
        KEEP(*(.eh_frame))
        LONG(0)
    } :text
    .gcc_except_table : { *(.gcc_except_table .gcc_except_table.*) } :text
#endif
    . = ALIGN(4096);
    .data : {
        *(.data .data.*)
        /* What the linker leaves of position-independent code's table. */
        *(.got .got.*)
        . = ALIGN(8);
        __preinit_array_start = .;
        KEEP(*(.preinit_array))
        __preinit_array_end = .;
        __init_array_start = .;
        KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*)))
        KEEP(*(.init_array))
        __init_array_end = .;
        __fini_array_start = .;
        KEEP(*(SORT_BY_INIT_PRIORITY(.fini_array.*)))
        KEEP(*(.fini_array))
        __fini_array_end = .;
    } :data
    /* The USER_TLS_LIBRARY bytes next to the thread pointer are the GL
     * library's, the runtime's .sos2.library_tls (threads.c): the first ones on
     * ARM, whose thread pointer lies below the block, else the last. The
     * program's own lie beside them. ld rounds to the segment's alignment when
     * it computes offsets from the thread pointer, the runtime to USER_TLS_ALIGN. */
    .tdata : ALIGN(USER_TLS_ALIGN) {
        __tls_start = .;
#if defined(__arm__) || defined(__aarch64__)
        __tls_library = .;
        KEEP(*(.sos2.library_tls))
        __tls_library_end = .;
#endif
        *(.tdata .tdata.*)
        __tls_data_end = .;
    } :data :tls
    .tbss (NOLOAD) : {
        *(.tbss .tbss.*)
#if !defined(__arm__) && !defined(__aarch64__)
        . = ALIGN(USER_TLS_ALIGN);
        __tls_library = .;
        KEEP(*(.sos2.library_tls))
        __tls_library_end = .;
#endif
        __tls_end = .;
    } :data :tls
    ASSERT(MAX(ALIGNOF(.tdata), ALIGNOF(.tbss)) <= USER_TLS_ALIGN,
           "Thread-local data aligned beyond USER_TLS_ALIGN")
    ASSERT(__tls_library_end - __tls_library == USER_TLS_LIBRARY,
           "No room for the GL library's TLS: link libsos2.a whole")
    . = __tls_end;
    .bss (NOLOAD) : { *(.bss .bss.* COMMON) } :data
    ASSERT(. < USER_IMAGE_END, "The program exceeds its window")
    /* Nothing runs .ctors, where a GCC without --enable-initfini-array puts
     * static constructors. */
    .ctors : { KEEP(*(.ctors .ctors.* .dtors .dtors.*)) }
    ASSERT(SIZEOF(.ctors) == 0, "Static constructors in .ctors: GCC needs --enable-initfini-array")
    /DISCARD/ : { *(.comment .note* .eh_frame_hdr) }
}
