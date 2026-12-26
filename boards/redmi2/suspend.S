    .syntax unified
    .arm
    .text
    .align 2

/* Warm entry after a power collapse, for every CPU (the firmware may keep one
 * warm-boot address): CPU 0, affinity 0 in MSM8916's single cluster, resumes
 * its saved context; the others restart as at cold boot. The firmware enters
 * it like a cold boot, with the MMU and caches off. */
    .global arm_warm_entry
    .type arm_warm_entry, %function
arm_warm_entry:
    mrc     p15, 0, r9, c0, c0, 5
    ands    r9, r9, #0xFF
    bne     arm_secondary_entry
    ldr     r9, =cpu0_resume
    b       arm_boot_mode

    .equ CTX_CPSR, 0
    .equ CTX_SP, 4
    .equ CTX_SCTLR, 8
    .equ CTX_ACTLR, 12
    .equ CTX_CPACR, 16
    .equ CTX_TTBR0, 20
    .equ CTX_TTBCR, 24
    .equ CTX_DACR, 28
    .equ CTX_CONTEXTIDR, 32
    .equ CTX_CNTKCTL, 36
    .equ CTX_TPIDRURW, 40
    .equ CTX_TPIDRURO, 44
    .equ CTX_PRRR, 48
    .equ CTX_NMRR, 52

/* int arm_cpu0_suspend(void (*power_down)(void)): saves CPU 0's context and
 * calls power_down. Returns 1 if power_down returns (the CPU stayed on), or 0
 * once the CPU has powered down and resumed through arm_warm_entry, with its
 * callee-saved registers, stack, modes and translation as before. As Linux's
 * cpu_suspend: the context reaches memory before the power-down, and the
 * resume rebuilds the CPU's state from it. The stack frame itself is read back
 * only with caching on again, through the L2 that stays powered. Ten registers
 * keep the stack 8-byte aligned for the call into C (AAPCS). */
    .global arm_cpu0_suspend
    .type arm_cpu0_suspend, %function
arm_cpu0_suspend:
    push    {r4-r12, lr}
    ldr     r4, =arm_cpu0_context
    mrs     r1, cpsr
    str     r1, [r4, #CTX_CPSR]
    str     sp, [r4, #CTX_SP]
    mrc     p15, 0, r1, c1, c0, 0   @ SCTLR
    str     r1, [r4, #CTX_SCTLR]
    mrc     p15, 0, r1, c1, c0, 1   @ ACTLR
    str     r1, [r4, #CTX_ACTLR]
    mrc     p15, 0, r1, c1, c0, 2   @ CPACR
    str     r1, [r4, #CTX_CPACR]
    mrc     p15, 0, r1, c2, c0, 0   @ TTBR0
    str     r1, [r4, #CTX_TTBR0]
    mrc     p15, 0, r1, c2, c0, 2   @ TTBCR
    str     r1, [r4, #CTX_TTBCR]
    mrc     p15, 0, r1, c3, c0, 0   @ DACR
    str     r1, [r4, #CTX_DACR]
    mrc     p15, 0, r1, c13, c0, 1  @ CONTEXTIDR
    str     r1, [r4, #CTX_CONTEXTIDR]
    mrc     p15, 0, r1, c14, c1, 0  @ CNTKCTL
    str     r1, [r4, #CTX_CNTKCTL]
    mrc     p15, 0, r1, c13, c0, 2  @ TPIDRURW
    str     r1, [r4, #CTX_TPIDRURW]
    mrc     p15, 0, r1, c13, c0, 3  @ TPIDRURO
    str     r1, [r4, #CTX_TPIDRURO]
    mrc     p15, 0, r1, c10, c2, 0  @ PRRR
    str     r1, [r4, #CTX_PRRR]
    mrc     p15, 0, r1, c10, c2, 1  @ NMRR
    str     r1, [r4, #CTX_NMRR]
    /* The context is uncached memory; clean it to the point of coherency
     * anyway, so the resume never depends on that mapping. */
    dsb     sy
    mcr     p15, 0, r4, c7, c10, 1  @ DCCMVAC
    add     r1, r4, #32
    mcr     p15, 0, r1, c7, c10, 1
    dsb     sy
    blx     r0
    mov     r0, #1
    pop     {r4-r12, pc}

cpu0_resume:
    ldr     r0, =cpu_records
    mcr     p15, 0, r0, c13, c0, 4       @ TPIDRPRW: CPU 0's record.
    cps     #0x12
    ldr     sp, =__irq_stack_top
    cps     #0x17
    ldr     sp, =__abort_stack_top
    cps     #0x1B
    ldr     sp, =__undef_stack_top
    cps     #0x13
    ldr     r0, =arm_process_vectors
    mcr     p15, 0, r0, c12, c0, 0       @ VBAR
    ldr     r4, =arm_cpu0_context
    ldr     r0, [r4, #CTX_ACTLR]
    mcr     p15, 0, r0, c1, c0, 1
    ldr     r0, [r4, #CTX_CPACR]
    mcr     p15, 0, r0, c1, c0, 2
    ldr     r0, [r4, #CTX_TTBCR]
    mcr     p15, 0, r0, c2, c0, 2
    ldr     r0, [r4, #CTX_DACR]
    mcr     p15, 0, r0, c3, c0, 0
    ldr     r0, [r4, #CTX_TTBR0]
    mcr     p15, 0, r0, c2, c0, 0
    ldr     r0, [r4, #CTX_CONTEXTIDR]
    mcr     p15, 0, r0, c13, c0, 1
    ldr     r0, [r4, #CTX_CNTKCTL]
    mcr     p15, 0, r0, c14, c1, 0
    ldr     r0, [r4, #CTX_TPIDRURW]
    mcr     p15, 0, r0, c13, c0, 2
    ldr     r0, [r4, #CTX_TPIDRURO]
    mcr     p15, 0, r0, c13, c0, 3
    ldr     r0, [r4, #CTX_PRRR]
    mcr     p15, 0, r0, c10, c2, 0
    ldr     r0, [r4, #CTX_NMRR]
    mcr     p15, 0, r0, c10, c2, 1
    mov     r0, #0
    mcr     p15, 0, r0, c8, c7, 0        @ TLBIALL
    dsb     sy
    isb
    ldr     sp, [r4, #CTX_SP]
    bl      arm_dcache_invalidate_local  @ The powered-up L1 holds nothing valid.
    ldr     r0, [r4, #CTX_SCTLR]
    dsb     sy
    mcr     p15, 0, r0, c1, c0, 0        @ MMU and caches as before.
    isb
    ldr     r0, [r4, #CTX_CPSR]
    msr     cpsr_cxsf, r0
    mov     r0, #0
    pop     {r4-r12, pc}

    .section .bss
    .balign 64
arm_cpu0_context:
    .space 64
    .section .note.GNU-stack, "", %progbits
