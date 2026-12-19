#include "x86.h"
#include "platform.h"

/* What x64's and x86's cpu.c share (x86.h): CPUID's answers, the CPUs'
 * stacks, the boot CPU's start and the SSE state a thread starts with. */
struct x86_features x86_features;
unsigned char x86_smap;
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

void kernel_main(const void *dtb);

/* The boot CPU, from boot.S: its record, descriptor tables and the TSC's
 * frequency (which time_us needs from its first call), then the kernel. */
_Noreturn void x86_boot(const void *start_info) {
    features();
    x86_smap = x86_features.smap;
    x86_idt_init();
    struct cpu_record *cpu = &cpu_records[0];
    cpu->self = cpu;
    cpu->index = 0;
    cpu->exception_sp = (uintptr_t)(x86_exception_stacks[0] + ARCH_EXCEPTION_STACK_BYTES);
    x86_cpu_setup(cpu);
    (void)x86_tsc_calibrate();
    kernel_main(start_info);
    for (;;) __asm__ volatile("cli\n hlt");
}

/* User SSE state: SSE needs no enabling past x86_cpu_setup's CR0 and CR4,
 * and the kernel never uses its registers, so they hold the user's between
 * restore and save. */
void user_runtime_init(void) { }
