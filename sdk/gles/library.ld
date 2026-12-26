/* The GL library's layout: at USER_LIBRARY_BASE its header, which is its entry
 * point, and code; then its data, its constructors, and its TLS, padded to the
 * USER_TLS_LIBRARY bytes that every program leaves free next to the thread
 * pointer (runtime/program.ld). engine/sdk.py preprocesses it. */
#include <user_abi.h>
ENTRY(sos2_library_header)
PHDRS
{
    text PT_LOAD FLAGS(5);
    data PT_LOAD FLAGS(6);
    tls PT_TLS FLAGS(4);
}
SECTIONS
{
    . = USER_LIBRARY_BASE;
    .text : {
        KEEP(*(.sos2.library))
        *(.text .text.*)
        *(.rodata .rodata.*)
        /* Tables of addresses, which the fixed address makes constant. */
        *(.data.rel.ro .data.rel.ro.*)
    } :text
    . = ALIGN(4096);
    .data : {
        *(.data .data.*)
        *(.got .got.*)
        . = ALIGN(8);
        __library_init_array_start = .;
        KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*)))
        KEEP(*(.init_array))
        __library_init_array_end = .;
    } :data
    .tdata : ALIGN(USER_TLS_ALIGN) {
        __library_tls_start = .;
        *(.tdata .tdata.*)
        __library_tls_end = .;
    } :data :tls
    .tbss (NOLOAD) : {
        *(.tbss .tbss.*)
        . = __library_tls_start + USER_TLS_LIBRARY;
    } :data :tls
    ASSERT(MAX(ALIGNOF(.tdata), ALIGNOF(.tbss)) <= USER_TLS_ALIGN,
           "The GL library's TLS aligned beyond USER_TLS_ALIGN")
    . = __library_tls_start + USER_TLS_LIBRARY;
    .bss (NOLOAD) : { *(.bss .bss.* COMMON) } :data
    ASSERT(. <= USER_LIBRARY_END, "The GL library exceeds its window")
    .ctors : { KEEP(*(.ctors .ctors.* .dtors .dtors.*)) }
    ASSERT(SIZEOF(.ctors) == 0, "Static constructors in .ctors: GCC needs --enable-initfini-array")
    /* Nothing unwinds through the library: Mesa has no exceptions. */
    /DISCARD/ : { *(.comment .note* .eh_frame .eh_frame_hdr .gcc_except_table*
                    .ARM.exidx* .ARM.extab*
                    .gnu.linkonce.armexidx.* .gnu.linkonce.armextab.*) }
}
