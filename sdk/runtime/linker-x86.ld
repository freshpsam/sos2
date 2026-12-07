/* Static x86 programs: ELF32 in the image window USER_IMAGE_BASE to
 * USER_IMAGE_END (include/user_abi.h), as sdk/runtime/linker-x64.ld for x64.
 * The code is at fixed addresses but for the distro's position-independent
 * libgcc, whose GOT the linker fills and keeps with the data. TLS is x86's
 * variant 2 (sdk/runtime/threads.c). */
ENTRY(_start)
PHDRS
{
    text PT_LOAD FLAGS(5);
    data PT_LOAD FLAGS(6);
    tls PT_TLS FLAGS(4);
}
SECTIONS
{
    . = 0x81000000;
    .text : {
        KEEP(*(.text._start))
        *(.text .text.*)
        *(.rodata .rodata.*)
    } :text
    /* Registered at startup (start.c); crtend.o's zero terminator replaced. */
    .eh_frame : {
        __eh_frame_start = .;
        KEEP(*(.eh_frame))
        LONG(0)
    } :text
    .gcc_except_table : { *(.gcc_except_table .gcc_except_table.*) } :text
    . = ALIGN(4096);
    .data : {
        *(.data .data.*)
        *(.got .got.* .got.plt)
        . = ALIGN(4);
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
    .tdata : {
        __tls_start = .;
        *(.tdata .tdata.*)
        __tls_data_end = .;
    } :data :tls
    .tbss (NOLOAD) : {
        *(.tbss .tbss.*)
        __tls_end = .;
    } :data :tls
    /* The TLS segment's own alignment, to which ld rounds the block when it
     * computes offsets from the thread pointer (variant 2). */
    __tls_align = MAX(1, MAX(ALIGNOF(.tdata), ALIGNOF(.tbss)));
    . = __tls_end;
    .bss (NOLOAD) : { *(.bss .bss.* COMMON) } :data
    ASSERT(. < 0x8c000000, "Native program exceeds image window")
    /* Nothing runs .ctors: a GCC configured without --enable-initfini-array
     * puts static constructors there (the distro's GCC uses .init_array). */
    .ctors : { KEEP(*(.ctors .ctors.* .dtors .dtors.*)) }
    ASSERT(SIZEOF(.ctors) == 0, "Static constructors in .ctors: GCC needs --enable-initfini-array")
    /DISCARD/ : { *(.comment .note* .eh_frame_hdr) }
}
