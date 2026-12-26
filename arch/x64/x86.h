#ifndef SOS2_X86_H
#define SOS2_X86_H
/* What arch/x64's files share among themselves and with arch/x86, which
 * builds apic.c, machine.c, mmu.c, smp.c and x86.c from here too. */
#include "smp.h"

/* The control registers' and MSRs' bits cpu.c sets (x64's SYSCALL MSRs and
 * FS/GS bases on x64 only). */
enum {
    MSR_PAT = 0x277,
    MSR_EFER = 0xc0000080,
    MSR_STAR = 0xc0000081,
    MSR_LSTAR = 0xc0000082,
    MSR_SFMASK = 0xc0000084,
    MSR_FS_BASE = 0xc0000100,
    MSR_GS_BASE = 0xc0000101,
    MSR_KERNEL_GS_BASE = 0xc0000102,
    EFER_SCE = 1,
    EFER_LME = 1 << 8,
    EFER_NXE = 1 << 11,
    CR0_MP = 1 << 1,
    CR0_EM = 1 << 2,
    CR0_TS = 1 << 3,
    CR0_NE = 1 << 5,
    CR0_WP = 1 << 16,
    CR4_PSE = 1 << 4,
    CR4_PAE = 1 << 5,
    CR4_PGE = 1 << 7,
    CR4_OSFXSR = 1 << 9,
    CR4_OSXMMEXCPT = 1 << 10,
    CR4_FSGSBASE = 1 << 16,
    CR4_PCIDE = 1 << 17,
    CR4_OSXSAVE = 1 << 18,
    CR4_SMEP = 1 << 20,
    CR4_SMAP = 1 << 21,
    CR4_PKE = 1 << 22,
    CR4_CET = 1 << 23,
    CR4_PKS = 1 << 24
};

/* Where smp.c copies the secondary CPUs' real-mode trampoline (boot.S): a
 * page below 1 MiB, which machine.c withholds from the page pool. */
#define X86_TRAMPOLINE 0x8000

/* CPUID's answers that the kernel acts on (cpu.c, mmu.c). x86 runs on CPUs
 * without NX or PAT too, as copy.sh's v86 reports none. */
struct x86_features {
    bool x2apic, tsc_deadline, smep, smap, invariant_tsc, nx, pat;
};
extern struct x86_features x86_features;

/* Each CPU's exception stack (arch/smp.h) and the stack of the faults that
 * stop it at once (x64's NMI, double fault and machine check; x86's double
 * fault): both above an unmapped guard page. */
#define X86_FATAL_STACK_BYTES (2 * 4096)
extern unsigned char x86_exception_stacks[CPU_MAX][ARCH_EXCEPTION_STACK_BYTES];
extern unsigned char x86_fatal_stacks[CPU_MAX][X86_FATAL_STACK_BYTES];
extern struct cpu_boot_record x86_cpu_boot[CPU_MAX];
extern const unsigned char x86_trampoline[], x86_trampoline_end[], x86_trampoline_root[];
extern const unsigned char x86_trap_stubs[];

/* machine.c: the IOAPICs ACPI lists, whose inputs apic.c masks. */
#define X86_IOAPICS 4
extern uintptr_t x86_ioapics[X86_IOAPICS];
extern unsigned x86_ioapic_count;

/* cpu.c: this CPU's descriptor tables, system registers and MSRs; the IDT
 * every CPU shares, set up once by the boot CPU (x86_boot, x86.c). */
void x86_cpu_setup(struct cpu_record *cpu);
void x86_idt_init(void);
/* x86.c: PAT, CR0 and CR4 as SOS2 wants them, the last of x86_cpu_setup; the
 * end of an exception in the kernel, or of an interrupt it does not take; and
 * the FXSAVE image of a thread never saved (user_runtime_restore): x87
 * control word 0x37F, MXCSR 0x1F80 and its mask, every register zero. */
void x86_control_setup(void);
_Noreturn void x86_fault_report(unsigned vector, uintptr_t error, uintptr_t pc, uintptr_t sp);
extern const unsigned char x86_fxsave_reset[512];
/* apic.c: the TSC's frequency, then the local APIC. */
extern uint64_t x86_tsc_frequency;
void x86_tsc_calibrate(void);
void x86_interrupt_eoi(void);
uint32_t x86_apic_id(void);
/* An IPI to apic_id: X86_IPI_INIT, X86_IPI_STARTUP(page) or a fixed vector. */
#define X86_IPI_INIT          0x4500u
#define X86_IPI_STARTUP(page) (0x4600u | (page))
void x86_send_ipi(uint32_t apic_id, uint32_t command);
/* smp.c: a secondary CPU's kernel fault, recorded with its failure text
 * for CPU 0, which panics; or its start that failed, with none. */
_Noreturn void x86_cpu_failed(struct cpu_record *cpu, const char *failure);
/* mmu.c: the kernel's translation root (x86's pointer table), for the
 * trampoline; and the trampoline's page, writable while smp.c copies it, then
 * executable. */
uintptr_t x86_kernel_root(void);
void x86_trampoline_page(bool writable);
#endif
