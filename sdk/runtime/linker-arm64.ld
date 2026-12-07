/* Static arm64 programs: ELF64 in the image window USER_IMAGE_BASE to
 * USER_IMAGE_END (include/user_abi.h), as sdk/runtime/linker-arm32.ld for ARM32. */
ENTRY(_start)

PHDRS
{
    text PT_LOAD FLAGS(5);
    data PT_LOAD FLAGS(6);
    tls PT_TLS FLAGS(4);
}

SECTIONS
{
    . = 0x1010000000;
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
    /* The first USER_TLS_LIBRARY (256) bytes after the TCB are the GL
     * library's (include/user_abi.h), the runtime's .sos2.library_tls
     * (threads.c); the program's own TLS follows them. Both are aligned to
     * USER_TLS_ALIGN (16), so their offsets from the thread pointer agree. */
    .tdata : ALIGN(16) {
        __tls_start = .;
        KEEP(*(.sos2.library_tls))
        __tls_library_end = .;
        *(.tdata .tdata.*)
        __tls_data_end = .;
    } :data :tls
    .tbss (NOLOAD) : {
        *(.tbss .tbss.*)
        __tls_end = .;
    } :data :tls
    ASSERT(MAX(ALIGNOF(.tdata), ALIGNOF(.tbss)) <= 16, "Thread-local data aligned beyond USER_TLS_ALIGN")
    ASSERT(__tls_library_end - __tls_start == 256, "No GL library TLS reserve: link libsos2.a whole")
    . = __tls_end;
    .bss (NOLOAD) : { *(.bss .bss.* COMMON) } :data
    ASSERT(. < 0x1020000000, "Native program exceeds image window")
    /DISCARD/ : { *(.comment .note*) }
}
