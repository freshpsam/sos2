#include "x86.h"
#include "platform.h"

/* What x64's and x86's cpu.c share (x86.h): CPUID's answers, the CPUs'
 * stacks and control registers, the boot CPU's start, the report of a fault
 * in the kernel and the SSE state a thread starts with. */
struct x86_features x86_features;
unsigned char x86_exception_stacks[CPU_MAX][ARCH_EXCEPTION_STACK_BYTES]
    __attribute__((aligned(4096)));
unsigned char x86_fatal_stacks[CPU_MAX][X86_FATAL_STACK_BYTES] __attribute__((aligned(4096)));

const unsigned char x86_fxsave_reset[512] __attribute__((aligned(16))) = {
    [0] = 0x7f, [1] = 0x03, [24] = 0x80, [25] = 0x1f, [28] = 0xff, [29] = 0xff};

static void features(void) {
    uint32_t r[4];
    x86_cpuid(0, 0, r);
    uint32_t highest = r[0];
    x86_cpuid(1, 0, r);
    x86_features.x2apic = r[2] & (1u << 21);
    x86_features.tsc_deadline = r[2] & (1u << 24);
    x86_features.pat = r[3] & (1u << 16);
    if (highest >= 7) {
        x86_cpuid(7, 0, r);
        x86_features.smep = r[1] & (1u << 7);
        x86_features.smap = r[1] & (1u << 20);
    }
    x86_cpuid(0x80000000, 0, r);
    uint32_t extended = r[0];
    if (extended >= 0x80000001 && extended < 0x8000ffff) {
        x86_cpuid(0x80000001, 0, r);
        x86_features.nx = r[3] & (1u << 20);
    }
    if (extended >= 0x80000007 && extended < 0x8000ffff) {
        x86_cpuid(0x80000007, 0, r);
        x86_features.invariant_tsc = r[3] & (1u << 8);
    }
}

void x86_control_setup(void) {
    /* Write-back, write-combining, uncached-minus and uncached, twice:
     * PWT alone selects write-combining, PCD and PWT uncached. Without PAT,
     * PWT alone is write-through. */
    if (x86_features.pat) x86_wrmsr(MSR_PAT, 0x0007010600070106ull);
    uintptr_t cr0, cr4;
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    cr0 = (cr0 | CR0_MP | CR0_NE | CR0_WP) & ~(uintptr_t)(CR0_EM | CR0_TS);
    __asm__ volatile("mov %0, %%cr0" : : "r"(cr0) : "memory");
    /* Off whatever firmware may leave on that SOS2 does not manage: XSAVE,
     * whose AVX state FXSAVE would not keep (CPUID then reports no
     * OSXSAVE, so the engine stays on SSE), user FS/GS base writes, PCIDs,
     * protection keys and control-flow enforcement. */
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    cr4 &= ~(uintptr_t)(CR4_FSGSBASE | CR4_PCIDE | CR4_OSXSAVE | CR4_PKE | CR4_CET | CR4_PKS);
    cr4 |= CR4_PGE | CR4_OSFXSR | CR4_OSXMMEXCPT;
#ifdef __i386__
    cr4 |= CR4_PSE | CR4_PAE; /* PSE for older v86 (boot.S) */
#endif
    if (x86_features.smep) cr4 |= CR4_SMEP;
    if (x86_features.smap) cr4 |= CR4_SMAP;
    __asm__ volatile("mov %0, %%cr4" : : "r"(cr4) : "memory");
}

/* A secondary CPU leaves it to CPU 0, as on ARM; on CPU 0 the boot error
 * screen shows the vector, where it happened and, for a page fault, the
 * address (locate it in kernel.elf). */
_Noreturn void x86_fault_report(unsigned vector, uintptr_t error, uintptr_t pc, uintptr_t sp) {
    struct cpu_record *cpu = arch_cpu_local();
    bool wide = sizeof(uintptr_t) == 8;
    uintptr_t address;
    __asm__ volatile("mov %%cr2, %0" : "=r"(address));
    static char texts[CPU_MAX][160];
    char *text = texts[cpu->index < CPU_MAX ? cpu->index : 0];
    char *p = stpcpy(text, vector < 32 ? "exception in protected kernel: vector "
                                       : "unexpected interrupt in protected kernel: vector ");
    p = decimal(p, vector);
    p = hex(stpcpy(p, wide ? " at RIP " : " at EIP "), pc);
    p = hex(stpcpy(p, ", error "), error);
    p = hex(stpcpy(p, wide ? ", RSP " : ", ESP "), sp);
    if (vector == 14) hex(stpcpy(p, ", address "), address);
    if (cpu->index) x86_cpu_failed(cpu, text);
    panic(text);
}

void kernel_main(const void *dtb);

/* The boot CPU, from boot.S: its record, descriptor tables and the TSC's
 * frequency (which time_us needs from its first call), then the kernel. */
_Noreturn void x86_boot(const void *start_info) {
    features();
    x86_idt_init();
    struct cpu_record *cpu = &cpu_records[0];
    cpu->self = cpu;
    cpu->index = 0;
    cpu->exception_sp = (uintptr_t)(x86_exception_stacks[0] + ARCH_EXCEPTION_STACK_BYTES);
    x86_cpu_setup(cpu);
    x86_tsc_calibrate();
    kernel_main(start_info);
    for (;;) __asm__ volatile("cli\n hlt");
}

/* User SSE state: SSE needs no enabling past x86_cpu_setup's CR0 and CR4,
 * and the kernel never uses its registers, so they hold the user's between
 * restore and save. */
void user_runtime_init(void) { }
