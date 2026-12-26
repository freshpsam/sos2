/* x86 entry: the bzImage's front (boards/v86/linux_boot.S), which v86 starts,
 * enters the kernel at x86_start in 32-bit protected mode, paging off,
 * interrupts masked, with EBX pointing to SOS2's boot information
 * (boards/pc/boot_info.h; arch/x64/machine.c). Without PAE, which
 * SOS2's x86 needs, it stops there. Otherwise it identity-maps all 4 GiB
 * with PAE's 2 MiB pages, write-back below 3 GiB and uncached above it,
 * where the device MMIO lies, turns paging on and calls x86_boot
 * (arch/x64/x86.c), whose CPU setup (cpu.c) turns no-execute on where the
 * CPU has it (copy.sh's v86 reports no NX). CR4.PSE goes on with PAE: CPUs
 * ignore it under PAE, but v86 before late 2026 (copy.sh's) takes 2 MiB pages
 * only with it. Devices' windows (arch/x64/mmu.c) replace some of its pages
 * from 3 GiB, and its tables are replaced at vm_init.
 *
 * Secondary CPUs start in real mode at X86_TRAMPOLINE, where smp.c copies
 * x86_trampoline with the kernel's translation root in its last word: they
 * turn paging on with the kernel's own tables and find their record by APIC
 * ID, as x64's do. */
#include "arch/smp.h"
#define X86_TRAMPOLINE 0x8000
#define EFER           0xc0000080
#define EFER_NXE       0x800
#define CR0_PG_WP_PE   0x80010001
#define CR4_PSE_PAE    0x30

    .section .text.boot, "ax"
    .code32
    .global x86_start
    .type x86_start, @function
x86_start:
    cli
    cld
    movl    %ebx, %esi              /* the boot information */
    movl    $__stack_top, %esp
    pushl   $2                      /* EFLAGS as at reset: no AC, NT or IOPL left by the loader */
    popfl
    movl    $1, %eax
    cpuid
    btl     $6, %edx                /* PAE */
    jnc     9f
    /* The pointer table's four entries (present alone: PAE reserves their
     * other bits) -> four directories of 512 2 MiB pages each: present,
     * writable, large; PCD|PWT (uncached) from 3 GiB. */
    xorl    %ecx, %ecx
1:  movl    %ecx, %eax
    shll    $12, %eax
    addl    $boot_pd, %eax
    orl     $1, %eax
    movl    %eax, boot_pdpt(, %ecx, 8)
    movl    $0, boot_pdpt + 4(, %ecx, 8)
    incl    %ecx
    cmpl    $4, %ecx
    jne     1b
    xorl    %ecx, %ecx
2:  movl    %ecx, %eax
    shll    $21, %eax
    orl     $0x83, %eax
    cmpl    $1536, %ecx
    jb      3f
    orl     $0x18, %eax
3:  movl    %eax, boot_pd(, %ecx, 8)
    movl    $0, boot_pd + 4(, %ecx, 8)
    incl    %ecx
    cmpl    $2048, %ecx
    jne     2b
    movl    $boot_pdpt, %eax
    movl    %eax, %cr3
    movl    %cr4, %eax
    orl     $CR4_PSE_PAE, %eax
    movl    %eax, %cr4
    movl    %cr0, %eax
    andl    $0x9fffffff, %eax       /* caches on: CD and NW clear */
    orl     $CR0_PG_WP_PE, %eax
    movl    %eax, %cr0
    lgdt    boot_gdt_pointer
    ljmp    $0x08, $4f
4:  movl    $0x10, %eax
    movw    %ax, %ds
    movw    %ax, %es
    movw    %ax, %ss
    xorl    %eax, %eax
    movw    %ax, %fs
    movw    %ax, %gs
    movl    $__stack_top, %esp
    subl    $12, %esp
    pushl   %esi
    call    x86_boot
9:  cli
    hlt
    jmp     9b
    .size x86_start, .-x86_start

    /* A secondary CPU with paging on, on the kernel's tables: its boot record
     * by initial APIC ID (smp.c's x86_cpu_boot), then x86_cpu_secondary on
     * its own stack. A CPU without a record halts. */
    .global x86_secondary_entry
    .type x86_secondary_entry, @function
x86_secondary_entry:
    movl    $0x10, %eax
    movw    %ax, %ds
    movw    %ax, %es
    movw    %ax, %ss
    movl    $1, %eax
    cpuid
    shrl    $24, %ebx
    movl    $x86_cpu_boot, %eax
    movl    $ARCH_CPU_MAX, %ecx
1:  cmpl    %ebx, (%eax)
    je      2f
    addl    $16, %eax
    decl    %ecx
    jnz     1b
3:  cli
    hlt
    jmp     3b
2:  movl    8(%eax), %esp
    movl    4(%eax), %edx
    testl   %edx, %edx
    jz      3b
    subl    $12, %esp
    pushl   %edx
    call    x86_cpu_secondary
    jmp     3b
    .size x86_secondary_entry, .-x86_secondary_entry

    /* The real-mode trampoline, which runs where smp.c copies it, at
     * X86_TRAMPOLINE: its addresses are X86_TRAMPOLINE plus their offset. */
#define T(label) (X86_TRAMPOLINE + (label - x86_trampoline))
    .section .rodata, "a"
    .p2align 4
    .global x86_trampoline, x86_trampoline_end
    .code16
x86_trampoline:
    cli
    cld
    movw    %cs, %ax
    movw    %ax, %ds
    lgdtl   (trampoline_gdt_pointer - x86_trampoline)
    movl    %cr0, %eax
    orl     $1, %eax
    movl    %eax, %cr0
    ljmpl   $0x08, $T(trampoline32)
    .code32
trampoline32:
    movl    $0x10, %eax
    movw    %ax, %ds
    movw    %ax, %es
    movw    %ax, %ss
    movl    %cr4, %eax
    orl     $CR4_PSE_PAE, %eax
    movl    %eax, %cr4
    movl    T(trampoline_root), %eax
    movl    %eax, %cr3
    /* EFER.NXE if CPUID reports NX: the kernel's tables mark pages
     * no-execute, a reserved bit without it. */
    movl    $0x80000000, %eax
    cpuid
    cmpl    $0x80000001, %eax
    jb      1f
    cmpl    $0x8000ffff, %eax
    ja      1f
    movl    $0x80000001, %eax
    cpuid
    btl     $20, %edx
    jnc     1f
    movl    $EFER, %ecx
    rdmsr
    orl     $EFER_NXE, %eax
    wrmsr
1:  movl    %cr0, %eax
    andl    $0x9fffffff, %eax
    orl     $CR0_PG_WP_PE, %eax
    movl    %eax, %cr0
    ljmp    $0x08, $x86_secondary_entry
    /* Descriptors already marked accessed: the CPU would otherwise write
     * that bit into this page, which is read-only once paging is on. */
    .p2align 3
trampoline_gdt:
    .quad 0
    .quad 0x00cf9b000000ffff        /* 0x08: 32-bit code */
    .quad 0x00cf93000000ffff        /* 0x10: data */
trampoline_gdt_pointer:
    .word 3 * 8 - 1
    .long T(trampoline_gdt)
    .p2align 2
    /* The kernel's root (arch/x64/mmu.c), below 4 GiB; smp.c sets it. */
    .global x86_trampoline_root
x86_trampoline_root:
trampoline_root:
    .long 0
x86_trampoline_end:
#undef T

    .p2align 3
boot_gdt:
    .quad 0
    .quad 0x00cf9b000000ffff        /* 0x08: 32-bit code, accessed */
    .quad 0x00cf93000000ffff        /* 0x10: data, accessed */
boot_gdt_pointer:
    .word 3 * 8 - 1
    .long boot_gdt

    .section .bss
    .p2align 12
    .global boot_pd
boot_pdpt: .skip 4096
boot_pd:   .skip 4 * 4096
    .section .note.GNU-stack, "", @progbits
