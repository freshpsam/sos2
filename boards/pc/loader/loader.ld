/* SOS2's UEFI loader as a position-independent ELF, whose segments
 * tools/package/efi.py turns into a PE32+ EFI application: on page boundaries
 * from 4 KiB on, where the PE headers end. The last one, without permissions,
 * holds the relocations, all relative, which become the PE's. */
ENTRY(efi_main)
PHDRS
{
    text PT_LOAD FLAGS(5);
    rodata PT_LOAD FLAGS(4);
    data PT_LOAD FLAGS(6);
    relocations PT_LOAD FLAGS(0);
}
SECTIONS
{
    . = 0x1000;
    .text : { *(.text .text.*) } :text
    . = ALIGN(4096);
    .rodata : { *(.rodata .rodata.*) } :rodata
    . = ALIGN(4096);
    .data : { *(.data .data.*) *(.got .got.*) } :data
    .bss : { *(.bss .bss.* COMMON) } :data
    . = ALIGN(4096);
    .rela.dyn : { *(.rela .rela.*) } :relocations
    /DISCARD/ : { *(.dynamic .dynsym .dynstr .hash .gnu.hash .interp .comment .note* .eh_frame*) }
}
