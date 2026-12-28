/* The program entry: sos2_main(start) (start.c), with the stack the kernel
 * provides and the start block's address (sdk/include/user_abi.h) in the first
 * argument register. ARM32 also has the EABI's thread pointer helper, and x86
 * a new thread's entry. */
#ifdef __x86_64__
    /* rdi holds sos2_main's argument; the stack is as a call leaves it. */
    .text
    .global _start
    .type _start, @function
_start:
    xorl    %ebp, %ebp
    jmp     sos2_main
    .size _start, .-_start
#elif defined(__i386__)
    /* ebx, the kernel's argument register, holds sos2_main's argument; the
     * stack is as a call leaves it (4 below a 16-byte boundary), so that it
     * is 16-byte aligned again as the argument is pushed. */
    .text
    .global _start
    .type _start, @function
_start:
    xorl    %ebp, %ebp
    subl    $8, %esp
    pushl   %ebx
    call    sos2_main
    ud2
    .size _start, .-_start
    /* A new thread (threads.c): its struct sos2_thread in ebx, the kernel's
     * argument register, to sos2_thread_main as cdecl passes it. */
    .global sos2_thread_start
    .type sos2_thread_start, @function
sos2_thread_start:
    xorl    %ebp, %ebp
    subl    $8, %esp
    pushl   %ebx
    call    sos2_thread_main
    ud2
    .size sos2_thread_start, .-sos2_thread_start
#elif defined(__aarch64__)
    .text
    .balign 4
    .global _start
    .type _start, %function
_start:
    b       sos2_main
    .size _start, .-_start
#else
    .syntax unified
    .arm
    .text
    .align 2
    .global _start
    .type _start, %function
_start:
    b       sos2_main
    .size _start, .-_start
    .global __aeabi_read_tp
    .type __aeabi_read_tp, %function
__aeabi_read_tp:
    mrc     p15, 0, r0, c13, c0, 3
    bx      lr
    .size __aeabi_read_tp, .-__aeabi_read_tp
#endif
    .section .note.GNU-stack, "", %progbits
