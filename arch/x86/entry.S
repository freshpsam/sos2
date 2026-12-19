/* x86 traps, user slices and kernel context switches, as arch/x64/entry.S in
 * 32-bit protected mode.
 *
 * Kernel services are serialized on the boot CPU. A user slice is a bounded
 * call, cpu_user_run, which saves the kernel's callee-saved registers on its
 * stack (struct cpu_record's kernel_sp) and enters user mode with IRET. Every
 * trap from user mode (INT 0x80, the scheduler's timer, a fault) arrives on
 * the CPU's exception stack (TSS ESP0), loads the kernel's data segments and
 * its GS (the CPU's record), saves the user's registers into the CPU's
 * struct cpu_trap, calls x86_trap_dispatch on the kernel stack and returns
 * from cpu_user_run: x64's contract. User mode runs with the flat user data
 * segment in DS, ES and SS, FS null and GS its thread's TLS segment
 * (arch/x86/cpu.c), all set again on every entry to it, so nothing a program
 * loads into them outlasts a trap. The kernel runs with interrupts masked;
 * the only ones it takes in kernel mode end an idle CPU's HLT (smp.c) or CPU
 * 0's standby sleep (apic.c), and only acknowledge. Any exception in kernel
 * mode is fatal; a double fault switches to the CPU's fatal stack.
 */
#include "arch/smp.h"
#define TRAP(offset)  %gs:(ARCH_CPU_TRAP + (offset))
#define CONTEXT_SP    28
#define CONTEXT_PC    32
#define CONTEXT_FLAGS 36
#define TRAP_VECTOR   40
#define TRAP_STATUS   44
#define TRAP_ADDRESS  48
#define TRAP_CS       52

    .text

    /* One 16-byte stub per vector, which pushes a zero error code where the
     * CPU pushes none, then the vector. cpu.c points the IDT at them. */
    .macro stub vector
    .balign 16
    .if (\vector == 8) || (\vector >= 10 && \vector <= 14) || (\vector == 17) || (\vector == 21) || (\vector == 29) || (\vector == 30)
    pushl   $\vector
    .else
    pushl   $0
    pushl   $\vector
    .endif
    jmp     x86_trap_common
    .endm

    .balign 16
    .global x86_trap_stubs
x86_trap_stubs:
    .altmacro
    .set vector, 0
    .rept 256
    stub %vector
    .set vector, vector + 1
    .endr
    .noaltmacro

    /* esp: vector, error code, then the CPU's frame: eip, cs, eflags, and
     * from user mode esp and ss. */
x86_trap_common:
    cmpl    $X86_WAKE_VECTOR, (%esp)
    je      acknowledge
    cmpl    $X86_SPURIOUS_VECTOR, (%esp)
    je      resume
    testb   $3, 12(%esp)
    jz      kernel_trap
    pushl   %eax
    movl    $X86_KERNEL_DS, %eax
    movw    %ax, %ds
    movw    %ax, %es
    movl    $X86_CPU_GS, %eax
    movw    %ax, %gs
    popl    %eax
    movl    %ebx, TRAP(0)
    movl    %ecx, TRAP(4)
    movl    %edx, TRAP(8)
    movl    %esi, TRAP(12)
    movl    %edi, TRAP(16)
    movl    %ebp, TRAP(20)
    movl    %eax, TRAP(24)
    movl    8(%esp), %eax
    movl    %eax, TRAP(CONTEXT_PC)
    movl    12(%esp), %eax
    movl    %eax, TRAP(TRAP_CS)
    movl    16(%esp), %eax
    movl    %eax, TRAP(CONTEXT_FLAGS)
    movl    20(%esp), %eax
    movl    %eax, TRAP(CONTEXT_SP)
    movl    (%esp), %eax            /* vector */
    movl    4(%esp), %ecx           /* error code */
    movl    %eax, %edx
    shll    $16, %edx
    movzwl  %cx, %ebx
    orl     %ebx, %edx
    movl    %edx, TRAP(TRAP_STATUS)
    movl    %cr2, %edx
    movl    %edx, TRAP(TRAP_ADDRESS)
    /* arch/arm32's codes: 2 a system call, 6 the timer, 3 or 4 a page fault on
     * an instruction fetch or data (the error code's I/D bit), 1 anything
     * else. */
    movl    $2, %edx
    cmpl    $X86_SYSCALL_VECTOR, %eax
    jne     1f
    movl    $0, TRAP(TRAP_STATUS)
    movl    $0, TRAP(TRAP_ADDRESS)
    jmp     2f
1:  movl    $6, %edx
    cmpl    $X86_TIMER_VECTOR, %eax
    je      2f
    movl    $1, %edx
    cmpl    $14, %eax
    jne     2f
    testl   $0x10, %ecx
    movl    $4, %edx
    jz      2f
    movl    $3, %edx
2:  movl    %edx, TRAP(TRAP_VECTOR)

    /* Back on the kernel stack that cpu_user_run left, to return from it.
     * Load clean kernel flags (IF=0, DF=0, AC=0, NT=0) so Ring-3 NT/AC/DF
     * cannot leak into Ring-0 or trigger #TS on a later iret. */
    movl    %gs:0, %esp
    pushl   $2
    popfl
    movl    %gs:ARCH_CPU_SELF, %eax
    addl    $ARCH_CPU_TRAP, %eax
    subl    $8, %esp
    pushl   %eax
    call    x86_trap_dispatch
    addl    $12, %esp
    popl    %edi
    popl    %esi
    popl    %ebx
    popl    %ebp
    ret

    /* The kernel was interrupted only if it halted: the scheduler's timer
     * ends CPU 0's standby sleep. Anything else is a fault. */
kernel_trap:
    cmpl    $X86_TIMER_VECTOR, (%esp)
    jne     kernel_fault
    /* An interrupt to acknowledge, in either mode, before returning to what
     * it interrupted: with the kernel's data segments, but GS untouched, and
     * nothing else but these caller-saved registers. */
acknowledge:
    pushl   %eax
    pushl   %ecx
    pushl   %edx
    pushl   %ds
    pushl   %es
    movl    $X86_KERNEL_DS, %eax
    movw    %ax, %ds
    movw    %ax, %es
    pushl   $2
    popfl
    call    x86_interrupt_eoi
    popl    %es
    popl    %ds
    popl    %edx
    popl    %ecx
    popl    %eax
resume:
    pushl   $2
    popfl
    addl    $8, %esp
    iret

    /* struct x86_fault (cpu.c): ebp up to eax, then the vector, the error
     * code and the CPU's frame, with the kernel's segments: the fault may
     * have hit cpu_user_run after it loaded the user's. */
kernel_fault:
    pushl   %eax
    pushl   %ebx
    pushl   %ecx
    pushl   %edx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    movl    $X86_KERNEL_DS, %eax
    movw    %ax, %ds
    movw    %ax, %es
    movl    $X86_CPU_GS, %eax
    movw    %ax, %gs
    movl    %esp, %eax
    cld
    pushl   %eax
    call    x86_kernel_fault
1:  cli
    hlt
    jmp     1b

    /* A double fault's task (cpu.c's task gate), on the CPU's fatal stack
     * with the kernel's segments, the error code pushed. */
    .global x86_double_fault
    .type x86_double_fault, @function
x86_double_fault:
    cld
    call    x86_double_fault_report
1:  cli
    hlt
    jmp     1b
    .size x86_double_fault, .-x86_double_fault

    /* void cpu_user_run(const struct user_context *): runs a user slice.
     * The flags keep only the arithmetic ones and the direction, with
     * interrupts on: no trap, alignment-check or I/O privilege state passes
     * between slices. */
    .global cpu_user_run
    .type cpu_user_run, @function
cpu_user_run:
    movl    4(%esp), %eax
    pushl   %ebp
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    movl    %esp, %gs:0             /* struct cpu_record's kernel_sp */
    pushl   $X86_USER_DS
    pushl   CONTEXT_SP(%eax)
    movl    CONTEXT_FLAGS(%eax), %ecx
    andl    $0xcd5, %ecx
    orl     $0x202, %ecx
    pushl   %ecx
    pushl   $X86_USER_CS
    pushl   CONTEXT_PC(%eax)
    movl    $X86_USER_DS, %ecx
    movw    %cx, %ds
    movw    %cx, %es
    xorl    %ecx, %ecx
    movw    %cx, %fs
    movl    $X86_USER_TLS, %ecx
    movw    %cx, %gs
    movl    0(%eax), %ebx
    movl    4(%eax), %ecx
    movl    8(%eax), %edx
    movl    12(%eax), %esi
    movl    16(%eax), %edi
    movl    20(%eax), %ebp
    movl    24(%eax), %eax
    iret
    .size cpu_user_run, .-cpu_user_run

/* Cooperative kernel-only stack switch, with interrupts masked; kernel C is
 * built with general registers only. The frame matches arch_kernel_frame
 * (arch/x86/include/arch/kernel_switch.h): edi, esi, ebx and ebp upwards
 * from ESP, then the return address. */
    .global kernel_switch
    .type kernel_switch, @function
kernel_switch:
    movl    4(%esp), %eax
    movl    8(%esp), %edx
    pushl   %ebp
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    movl    %esp, (%eax)
    movl    %edx, %esp
    popl    %edi
    popl    %esi
    popl    %ebx
    popl    %ebp
    ret
    .size kernel_switch, .-kernel_switch

    /* jmp_buf (include/boot/setjmp.h): ebx, esi, edi, ebp, esp, eip. */
    .global sos2_boot_setjmp, sos2_boot_longjmp
    .type sos2_boot_setjmp, @function
sos2_boot_setjmp:
    movl    4(%esp), %eax
    movl    %ebx, 0(%eax)
    movl    %esi, 4(%eax)
    movl    %edi, 8(%eax)
    movl    %ebp, 12(%eax)
    leal    4(%esp), %ecx
    movl    %ecx, 16(%eax)
    movl    (%esp), %ecx
    movl    %ecx, 20(%eax)
    xorl    %eax, %eax
    ret
    .size sos2_boot_setjmp, .-sos2_boot_setjmp
    .type sos2_boot_longjmp, @function
sos2_boot_longjmp:
    movl    4(%esp), %edx
    movl    8(%esp), %eax
    testl   %eax, %eax
    jnz     1f
    movl    $1, %eax
1:  movl    0(%edx), %ebx
    movl    4(%edx), %esi
    movl    8(%edx), %edi
    movl    12(%edx), %ebp
    movl    16(%edx), %esp
    jmp     *20(%edx)
    .size sos2_boot_longjmp, .-sos2_boot_longjmp
    .section .note.GNU-stack, "", @progbits
