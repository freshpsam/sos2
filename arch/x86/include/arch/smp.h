#ifndef SOS2_ARCH_SMP_H
#define SOS2_ARCH_SMP_H

/* CPUs the kernel runs. */
#define ARCH_CPU_MAX 8

/* Each CPU's exception stack, whose lowest page is an unmapped guard: the
 * stack every trap from user mode arrives on (TSS ESP0), as x64's. Kernel-mode
 * exceptions stay on the stack they hit but a double fault, whose task gate
 * moves to the CPU's fatal stack (arch/x86/cpu.c). ARCH_CPU_* are offsets in
 * struct cpu_record (include/smp.h), which the assembly reads through GS:
 * the stack's top, the record itself and its index. */
#define ARCH_EXCEPTION_STACK_BYTES (4 * 4096)
#define ARCH_CPU_EXCEPTION_SP      4
#define ARCH_CPU_SELF              8
#define ARCH_CPU_INDEX             12
/* struct cpu_record's trap, which entry.S fills (struct cpu_trap). */
#define ARCH_CPU_TRAP 608

/* Interrupt vectors: the scheduler's timer, the wake an idle CPU halts for
 * (smp.c), the system call gate and the spurious one, the local APIC's and
 * the masked 8259s' (arch/x64/apic.c). The kernel takes no other. */
#define X86_TIMER_VECTOR    0x20
#define X86_SYSCALL_VECTOR  0x80
#define X86_WAKE_VECTOR     0xf0
#define X86_SPURIOUS_VECTOR 0xff
/* GDT selectors (arch/x86/cpu.c): the kernel's code and data, the user's data
 * and code at RPL 3 (x64's numbers), the CPU's TSS, its record (GS in the
 * kernel), the running thread's TLS block (GS in user mode) and the double
 * fault's TSS. Each CPU has its own GDT, so the same selectors name its own
 * record and TLS descriptor. */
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

/* Fixed 16-byte records arch/x86/boot.S reads on a secondary CPU's first
 * entry: its APIC ID, its record and the top of its stack. */
struct cpu_boot_record {
    uint32_t mpidr;
    struct cpu_record *cpu;
    uintptr_t sp;
    uint32_t reserved;
};

/* stack: the CPU's CPU_STACK_BYTES, whose lowest page is an unmapped guard
 * (arch/x64/mmu.c). */
#define CPU_BOOT_RECORD(id, cpu, stack) \
    ((struct cpu_boot_record){(id), (cpu), (stack) + 8 * 4096, 0})
#endif
#endif
