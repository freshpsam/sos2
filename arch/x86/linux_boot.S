/* A Linux boot protocol (2.03) front for the x86 kernel, which the v86
 * emulator's page starts (https://copy.sh/v86/) from a bzImage and an
 * initrd, as QEMU's PC with -kernel does (make x86-run).
 * tools/package_v86.py appends the kernel's loadable bytes, as they lie from
 * its lowest address, and fills in the fields at 0x230 and the boot
 * information's command line.
 *
 * The loader puts this image below 1 MiB and enters it at 0x200 in real
 * mode, with the kernel's bytes at code32_start (1 MiB) and the initrd where
 * it chooses: v86 at 64 MiB, where the kernel itself goes. So this image
 * reads the BIOS's memory map (int 15h, e820) into SOS2's boot information
 * (include/boot/sos2_boot_info.h), turns A20 on, enters protected mode,
 * moves the initrd past the kernel when they overlap, copies the kernel to
 * its addresses, clears the rest of its memory and enters x86_start (boot.S)
 * with EBX pointing to the boot information, the initrd as its resources.
 * It names no framebuffer, ACPI root or disk: the kernel sets the Bochs
 * display's mode and finds ACPI in the BIOS area itself (arch/x64/machine.c).
 * https://www.kernel.org/doc/html/latest/arch/x86/boot.html */
#include "sos2_boot_info.h"
#define SMAP 0x534d4150

    .code16
    .text
    .global _start
_start:
    .org 0x1f1
    .byte 0                 /* setup_sects: tools/package_v86.py */
    .word 0                 /* root_flags */
    .long 0                 /* syssize: tools/package_v86.py */
    .word 0, 0xffff, 0      /* ram_size, vid_mode, root_dev */
    .word 0xaa55            /* boot_flag */
    jmp     setup           /* 0x200: the loader's entry, CS = this image's + 0x20 */
    .org 0x202
    .ascii  "HdrS"
    .word   0x0203          /* version */
    .long   0               /* realmode_swtch */
    .word   0x1000          /* start_sys_seg */
    .word   0               /* kernel_version */
    .byte   0               /* type_of_loader */
    .byte   1               /* loadflags: the kernel's bytes go to 1 MiB */
    .word   0               /* setup_move_size */
code32_start:
    .long   0x100000
ramdisk_image:
    .long   0
ramdisk_size:
    .long   0
    .long   0               /* bootsect_kludge */
    .word   0               /* heap_end_ptr */
    .byte   0, 0            /* ext_loader_ver, ext_loader_type */
    .long   0               /* cmd_line_ptr: v86 gives none */
    .long   0x7fffffff      /* initrd_addr_max: the kernel maps RAM below 2 GiB */

    /* tools/package_v86.py's, at 0x230: x86_start, the kernel's lowest
     * address, how many of its bytes follow this image (a multiple of 4) and
     * the end of its memory (a multiple of 4). */
    .org 0x230
kernel_entry:
    .long 0
kernel_base:
    .long 0
kernel_bytes:
    .long 0
kernel_end:
    .long 0

setup:
    cli
    cld
    mov     %cs, %ax
    sub     $0x20, %ax
    mov     %ax, %ds
    mov     %ax, %es
    mov     $no_initrd, %si
    cmpl    $0, ramdisk_size
    je      fail

    /* The BIOS's memory map: e820's 20 bytes into each of the boot
     * information's 24-byte entries. */
    xor     %ebx, %ebx
    mov     $boot_info + SOS2_BOOT_INFO_MEMMAP, %di
1:  mov     $0xe820, %eax
    mov     $20, %ecx
    mov     $SMAP, %edx
    int     $0x15
    jc      2f
    cmp     $SMAP, %eax
    jne     2f
    incl    boot_info + SOS2_BOOT_INFO_MEMMAP_ENTRIES
    add     $SOS2_MEMMAP_ENTRY_SIZE, %di
    test    %ebx, %ebx
    jz      2f
    cmpl    $SOS2_BOOT_MEMMAP_MAX, boot_info + SOS2_BOOT_INFO_MEMMAP_ENTRIES
    jb      1b
2:  mov     $no_map, %si
    cmpl    $0, boot_info + SOS2_BOOT_INFO_MEMMAP_ENTRIES
    je      fail

    in      $0x92, %al      /* A20 on, through the fast gate */
    or      $0x02, %al
    and     $0xfe, %al
    out     %al, $0x92

    cli
    xor     %ebp, %ebp      /* this image's address, for protected mode */
    mov     %ds, %bp
    shl     $4, %ebp
    add     %ebp, gdt_address
    add     %ebp, protected_entry
    lgdtl   gdt_descriptor
    mov     %cr0, %eax
    or      $1, %eax
    mov     %eax, %cr0
    ljmpl   *protected_entry

/* SI's message on the BIOS's screen, then a stop. */
fail:
    lodsb
    test    %al, %al
    jz      1f
    mov     $0x0e, %ah
    mov     $0x0007, %bx
    int     $0x10
    jmp     fail
1:  hlt
    jmp     1b

    .code32
protected:
    mov     $0x10, %eax
    mov     %eax, %ds
    mov     %eax, %es
    mov     %eax, %fs
    mov     %eax, %gs
    mov     %eax, %ss
    cld

    /* An initrd that overlaps the kernel moves up past its end, copied from
     * its own end, a dword at a time (the last one may read past it). */
    mov     ramdisk_image(%ebp), %esi
    mov     ramdisk_size(%ebp), %ecx
    mov     kernel_end(%ebp), %edi
    cmp     %edi, %esi
    jae     1f
    lea     (%esi,%ecx), %eax
    cmp     kernel_base(%ebp), %eax
    jbe     1f
    add     $0xfff, %edi
    and     $~0xfff, %edi
    mov     %edi, ramdisk_image(%ebp)
    add     $3, %ecx
    shr     $2, %ecx
    lea     -4(%esi,%ecx,4), %esi
    lea     -4(%edi,%ecx,4), %edi
    std
    rep movsl
    cld

    /* The kernel's bytes to its addresses (tools/package_v86.py checks they
     * lie below them), then zeros to the end of its memory. */
1:  mov     code32_start(%ebp), %esi
    mov     kernel_base(%ebp), %edi
    mov     kernel_bytes(%ebp), %ecx
    shr     $2, %ecx
    rep movsl
    mov     kernel_end(%ebp), %ecx
    sub     %edi, %ecx
    shr     $2, %ecx
    xor     %eax, %eax
    rep stosl

    mov     ramdisk_image(%ebp), %eax
    mov     %eax, boot_info + SOS2_BOOT_INFO_MODULE(%ebp)
    mov     ramdisk_size(%ebp), %eax
    mov     %eax, boot_info + SOS2_BOOT_INFO_MODULE + 8(%ebp)
    lea     boot_info(%ebp), %ebx
    jmp     *kernel_entry(%ebp)

no_initrd:
    .asciz  "SOS2: no initrd. Give the loader sos2-x86.initrd too."
no_map:
    .asciz  "SOS2: the BIOS gave no memory map."

    .p2align 3
gdt:
    .quad   0
    .quad   0x00cf9a000000ffff          /* 0x08: flat 32-bit code */
    .quad   0x00cf92000000ffff          /* 0x10: flat data */
gdt_descriptor:
    .word   gdt_descriptor - gdt - 1
gdt_address:
    .long   gdt
protected_entry:
    .long   protected
    .word   0x08

    /* SOS2's boot information, zero but for its header and what this image
     * fills in; tools/package_v86.py finds it by its magic and writes the
     * command line. */
    .p2align 3
boot_info:
    .quad   SOS2_BOOT_INFO_MAGIC
    .long   SOS2_BOOT_INFO_VERSION, SOS2_BOOT_INFO_SIZE
    .fill   SOS2_BOOT_INFO_SIZE - 16, 1, 0
