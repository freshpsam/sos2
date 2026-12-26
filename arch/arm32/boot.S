#include "arch/smp.h"
#include "boot/arm_trial.h"
    .syntax unified
    .arm
    .section .text.boot, "ax", %progbits
    .global _start
    .type _start, %function
_start:
    b       boot_entry
    /* ARM zImage-shaped header, not a Linux decompressor. lk2nd loads this
     * raw image at 0x80008000 and calls it in ARM state with the DTB in r2.
     * Bytes 8..15 remain zero: lk2nd also examines the ARM64 text_offset there. */
    .space 0x24 - (. - _start), 0
    .word 0x016F2818
    .word 0
    .word __file_end - _start
    .space 0x40 - (. - _start), 0

#ifdef ARM_TRIALS
    .word   ARM_TRIAL_MAGIC, __image_end
    /* Run in the staged copy. r0 = Image, r1 = file bytes (word aligned),
     * r2 = firmware DTB, r3 = handoff, r4 = link address. No stack until
     * the new Image has replaced this kernel. */
    .org    ARM_TRIAL_ENTRY
    mov     r5, r4
1:  ldr     r6, [r0], #4
    str     r6, [r5], #4
    subs    r1, r1, #4
    bne     1b
    dsb     sy
#ifdef SOS2_BOARD_NEXUS5
    /* The old kernel ran with instruction caching behind Krait's early
     * mappings. Discard any remaining alias of the replaced text from the
     * unified cache before enabling those mappings again. */
    mov     r6, r4
1:  mcr     p15, 0, r6, c7, c6, 1
    add     r6, r6, #32
    cmp     r6, r5
    blo     1b
    dsb     sy
#endif
    mcr     p15, 0, r1, c7, c5, 0  @ discard the previous kernel's instructions
    mcr     p15, 0, r1, c7, c5, 6
    dsb     sy
    isb
    mov     r10, r3
    add     r4, r4, #(trial_start - _start)
    bx      r4
boot_entry:
    mov     r10, #0
trial_start:
#else
boot_entry:
#endif
    mov     r9, #0
    mov     r8, r2
    b       arm_boot_mode
    .global arm_secondary_entry
arm_secondary_entry:
    ldr     r9, =secondary_stacks
    /* A CPU's state set up from what a loader or a power-up leaves; then on
     * to r9, or with 0 to the kernel's start. r8 and r10 are kept. */
    .global arm_boot_mode
arm_boot_mode:
    mrs     r0, cpsr
    and     r0, r0, #0x1F
    cmp     r0, #0x13           @ Non-secure SVC is lk2nd's direct ARM32 path.
    beq     svc_entry
    cmp     r0, #0x1A           @ Also accept HYP for a virtualized loader.
    bne     unsupported_entry

    /* ARM boot protocol requires MMU and D-cache off. Do not discard dirty
     * cache lines by blindly clearing these bits in a nonconforming handoff. */
    mrc     p15, 4, r0, c1, c0, 0   @ HSCTLR: current HYP translation/cache state.
    tst     r0, #5
    bne     unsupported_entry
    ldr     r0, =hyp_vectors
    mcr     p15, 4, r0, c12, c0, 0  @ HVBAR, before changing HYP control registers.
    mov     r0, #0
    mcr     p15, 4, r0, c1, c1, 0   @ HCR: no stage 2, routing, or traps.
    mcr     p15, 4, r0, c1, c1, 2   @ HCPTR
    mcr     p15, 4, r0, c1, c1, 3   @ HSTR
    mcrr    p15, 4, r0, r0, c14     @ CNTVOFF: virtual and physical time agree.
    mrc     p15, 4, r0, c1, c1, 1   @ HDCR: retain only the implemented PMU count.
    and     r0, r0, #0x1F
    mcr     p15, 4, r0, c1, c1, 1
    mov     r0, #3
    mcr     p15, 4, r0, c14, c1, 0  @ CNTHCTL: permit PL1 physical timer accesses.
    mrc     p15, 0, r0, c0, c0, 0
    mcr     p15, 4, r0, c0, c0, 0   @ VPIDR: retain the real CPU identity.
    mrc     p15, 0, r0, c0, c0, 5
    mcr     p15, 4, r0, c0, c0, 5   @ VMPIDR
    ldr     r0, =0x1D3              @ ARM, little-endian SVC; A/I/F masked.
    msr     spsr_cxsf, r0
    adr     r0, svc_entry
    msr     ELR_hyp, r0
    isb
    eret

svc_entry:
    cpsid   aif
    mrc     p15, 0, r0, c1, c0, 0  @ SCTLR
    tst     r0, #5
    bne     unsupported_entry
    bic     r0, r0, #(1 << 1)      @ No alignment checks: the engine relies on
                                   @ unaligned access (the Nexus 5's bootloader
                                   @ leaves the check on); the kernel avoids it.
    bic     r0, r0, #(1 << 13)     @ Use VBAR, not the legacy high-vector address.
    bic     r0, r0, #(1 << 25)     @ Little-endian exception data accesses.
    bic     r0, r0, #(1 << 30)     @ Exception handlers run in ARM state.
    /* Instruction caching works with translation disabled. Data caching waits
     * for audited RAM/MMIO mappings; never cache the inherited framebuffer.
     * Not on the Nexus 5: with translation off nothing is execute-never, so
     * ARMv7 lets the core fetch instructions speculatively from any address,
     * and Krait's predicted or prefetched fetches reach memory its TrustZone
     * protects, which answers with a watchdog reset (the bootloader then
     * reports bootreason=wdog_reset). Whether they do depends on how the
     * code lies, so a build that starts proves nothing. The instruction cache
     * and branch prediction there wait for translation, which arm_early_mmu
     * (arch/arm32/boot_cache.c) turns on once BSS is cleared, behind tables
     * where only the kernel's text is executable, until vm_init
     * (arch/arm32/mmu.c) installs the kernel's own. */
    mov     r1, #0
    dsb     sy
    mcr     p15, 0, r1, c7, c5, 0   @ ICIALLU
    mcr     p15, 0, r1, c7, c5, 6   @ BPIALL
    dsb     sy
#ifdef SOS2_BOARD_NEXUS5
    bic     r0, r0, #(1 << 12)      @ no instruction cache
    bic     r0, r0, #(1 << 11)      @ no branch prediction
#else
    orr     r0, r0, #(1 << 12)
#endif
    mcr     p15, 0, r0, c1, c0, 0
    isb
    cmp     r9, #0
    bxne    r9
    ldr     r0, =cpu_records
    mcr     p15, 0, r0, c13, c0, 4  @ TPIDRPRW: privileged per-CPU continuation.
    cps     #0x12
    ldr     sp, =__irq_stack_top
    cps     #0x17
    ldr     sp, =__abort_stack_top
    cps     #0x1B
    ldr     sp, =__undef_stack_top
    cps     #0x13
    ldr     r0, =arm_process_vectors
    ldr     sp, =__stack_top
    mcr     p15, 0, r0, c12, c0, 0  @ VBAR
    isb
    ldr     r0, =__bss_start
    ldr     r1, =__bss_end
    mov     r3, #0
    mov     r4, #0
    mov     r5, #0
    mov     r6, #0
    /* The linker script aligns BSS boundaries to 16 bytes. */
1:  cmp     r0, r1
    bhs     2f
    stmia   r0!, {r3-r6}
    b       1b
2:
#ifdef ARM_TRIALS
    cmp     r10, #0
    movne   r0, r10
    blne    arm_trial_enter
    dsb     sy
#endif
#ifdef SOS2_BOARD_NEXUS5
    bl      arm_early_mmu           @ the instruction cache, behind translation
#endif
    mov     r0, r8
    bl      kernel_main
    b       unsupported_entry

#ifdef ARM_TRIALS
    /* Identity mapping, D-cache already cleaned and off. Drop the Nexus
     * early mappings and instruction speculation before leaving our text. */
    .global arm_trial_jump
    .type arm_trial_jump, %function
arm_trial_jump:
    ldr     r4, =_start
    add     r5, r0, #ARM_TRIAL_ENTRY
    mrc     p15, 0, r6, c1, c0, 0
    bic     r6, r6, #1
    bic     r6, r6, #(3 << 11)
    dsb     sy
    mcr     p15, 0, r6, c1, c0, 0
    isb
    bx      r5
#endif

secondary_stacks:
    mrc     p15, 0, r0, c0, c0, 5
    bic     r0, r0, #0xFF000000
    ldr     r4, =arm_cpu_boot
    mov     r5, #ARCH_CPU_MAX
3:  ldr     r1, [r4]
    cmp     r0, r1
    beq     4f
    add     r4, r4, #32
    subs    r5, r5, #1
    bne     3b
    b       unsupported_entry
4:  cps     #0x12
    ldr     sp, [r4, #12]
    cps     #0x17
    ldr     sp, [r4, #16]
    cps     #0x1B
    ldr     sp, [r4, #20]
    cps     #0x13
    ldr     sp, [r4, #8]
    ldr     r0, [r4, #4]
    mcr     p15, 0, r0, c13, c0, 4
    ldr     r1, =arm_process_vectors
    mcr     p15, 0, r1, c12, c0, 0
    isb
    bl      arm_cpu_secondary

unsupported_entry:
    /* No verified display or console is available at this stage. */
    yield
    b       unsupported_entry

    .balign 32
hyp_vectors:
    /* Unexpected HYP exceptions cannot use the lower-mode exception ABI. */
    .rept 8
    b       unsupported_entry
    .endr
    .ltorg

    /* CPU 0's stacks for its exception modes, a page each above an unmapped
     * guard page (arch/arm32/mmu.c). */
    .section .stacks, "aw", %nobits
    .balign 4096
    .global __irq_guard, __abort_guard, __undef_guard
    .global __irq_stack_top, __abort_stack_top, __undef_stack_top
__irq_guard:
    .space 2 * 4096
__irq_stack_top:
__abort_guard:
    .space 2 * 4096
__abort_stack_top:
__undef_guard:
    .space 2 * 4096
__undef_stack_top:

    .section .note.GNU-stack, "", %progbits
