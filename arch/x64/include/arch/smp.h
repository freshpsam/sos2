#ifndef SOS2_ARCH_SMP_H
#define SOS2_ARCH_SMP_H

/* CPUs the kernel runs. */
#define ARCH_CPU_MAX 8
/* A CPU's TLB maintenance is its own: the others look at the mapping epoch
 * before they return to user mode (kernel/smp.c). */
#define ARCH_TLB_BROADCAST 0

/* Each CPU's exception stack, whose lowest page is an unmapped guard: the
 * stack traps from user mode arrive on (TSS RSP0 or ESP0) and, on x64, the
 * IST stack of every exception, as arm64's exception stacks. x86's
 * kernel-mode exceptions stay on the stack they hit but a double fault, whose
 * task gate moves to the CPU's fatal stack (arch/x86/cpu.c). ARCH_CPU_* are
 * offsets in struct cpu_record (kernel/smp.h), which the assembly reads
 * through GS: the stack's top, the record itself, its index and the trap,
 * which entry.S fills (struct cpu_trap). */
#define ARCH_EXCEPTION_STACK_BYTES (4 * 4096)
#define ARCH_CPU_EXCEPTION_SP      (1 * __SIZEOF_POINTER__)
#define ARCH_CPU_SELF              (2 * __SIZEOF_POINTER__)
#define ARCH_CPU_INDEX             (3 * __SIZEOF_POINTER__)
#ifdef __i386__
#define ARCH_CPU_TRAP 608
#else
#define ARCH_CPU_TRAP 736
#endif

/* Interrupt vectors: the scheduler's timer, x86's system call gate, the wake
 * an idle CPU halts for (smp.c) and the spurious one, the local APIC's and
 * the masked 8259s' (apic.c). The kernel takes no other. */
#define X86_TIMER_VECTOR    0x20
#define X86_SYSCALL_VECTOR  0x80
#define X86_WAKE_VECTOR     0xf0
#define X86_SPURIOUS_VECTOR 0xff
/* GDT selectors (cpu.c): the kernel's code and data, the user's data and code
 * at RPL 3, as SYSCALL and SYSRET's STAR layout wants them, and the CPU's
 * TSS; on x86 also its record (GS in the kernel), the running thread's TLS
 * block (GS in user mode) and the double fault's TSS. Each CPU has its own
 * GDT, so the same selectors name its own record and TLS descriptor. */
#define X86_KERNEL_CS 0x08
#define X86_KERNEL_DS 0x10
#define X86_USER_DS   0x1b
#define X86_USER_CS   0x23
#define X86_TSS       0x28
#define X86_CPU_GS    0x30
#define X86_USER_TLS  0x3b
#define X86_FAULT_TSS 0x40

#ifndef __ASSEMBLER__
#include <stdint.h>

struct cpu_record;

/* Fixed records of four words boot.S reads on a secondary CPU's first entry:
 * its APIC ID, its record and the top of its stack. */
struct cpu_boot_record {
    uintptr_t mpidr;
    struct cpu_record *cpu;
    uintptr_t sp, reserved;
};

/* stack: the CPU's CPU_STACK_BYTES, whose lowest page is an unmapped guard
 * (arch/x64/mmu.c). */
#define CPU_BOOT_RECORD(id, cpu, stack) \
    ((struct cpu_boot_record){(id), (cpu), (stack) + 8 * 4096, 0})
#endif
#endif
