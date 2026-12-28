#include "x86.h"

/* Each CPU's descriptor tables and system registers, and the kernel's faults
 * (the boot CPU's start, which x86 shares: x86.c). The GDT holds the
 * kernel's code and data, the user's data and code (SYSCALL and SYSRET's
 * STAR layout) and the CPU's TSS, whose RSP0 and IST1 are its exception stack
 * and IST2 its fatal stack. One IDT serves every CPU: its exceptions run on
 * IST1, NMI, double fault and machine check on IST2, interrupts on the stack
 * they arrive on (RSP0's from user mode). x64's syscall state: SYSCALL to
 * x86_syscall_entry with interrupts, traps, direction and alignment checks
 * masked.
 * https://www.intel.com/content/www/us/en/developer/articles/technical/intel-sdm.html */
struct __attribute__((packed)) tss {
    uint32_t reserved0;
    uint64_t rsp[3], reserved1, ist[7], reserved2;
    uint16_t reserved3, iomap;
};

_Static_assert(sizeof(struct tss) == 104, "TSS");

struct gate {
    uint16_t offset0, selector;
    uint8_t ist, type;
    uint16_t offset1;
    uint32_t offset2, reserved;
};

_Static_assert(sizeof(struct gate) == 16, "IDT gate");

static struct tss tss[CPU_MAX] __attribute__((aligned(64)));
static uint64_t gdt[CPU_MAX][7] __attribute__((aligned(64)));
static struct gate idt[256] __attribute__((aligned(4096)));

void x86_idt_init(void) {
    for (unsigned v = 0; v < 256; ++v) {
        uintptr_t entry = (uintptr_t)(x86_trap_stubs + 16 * v);
        uint8_t ist = v == 2 || v == 8 || v == 18 ? 2 : v < 32 ? 1 : 0;
        idt[v] = (struct gate){.offset0 = (uint16_t)entry,
                               .selector = X86_KERNEL_CS,
                               .ist = ist,
                               .type = 0x8e,
                               .offset1 = (uint16_t)(entry >> 16),
                               .offset2 = (uint32_t)(entry >> 32)};
    }
}

void x86_cpu_setup(struct cpu_record *cpu) {
    unsigned i = cpu->index;
    tss[i] = (struct tss){
        .rsp = {cpu->exception_sp},
        .ist = {cpu->exception_sp, (uintptr_t)(x86_fatal_stacks[i] + X86_FATAL_STACK_BYTES)},
        .iomap = sizeof(struct tss)};
    uintptr_t base = (uintptr_t)&tss[i];
    gdt[i][0] = 0;
    gdt[i][1] = 0x00209a0000000000; /* kernel code, 64-bit */
    gdt[i][2] = 0x0000920000000000; /* kernel data */
    gdt[i][3] = 0x0000f20000000000; /* user data */
    gdt[i][4] = 0x0020fa0000000000; /* user code, 64-bit */
    gdt[i][5] = (sizeof(struct tss) - 1) | (base & 0xffffff) << 16 | 0x89ull << 40 |
                (uint64_t)(base >> 24 & 0xff) << 56;
    gdt[i][6] = base >> 32;

    struct __attribute__((packed)) {
        uint16_t limit;
        uint64_t base;
    } gdtr = {sizeof(gdt[i]) - 1, (uintptr_t)gdt[i]}, idtr = {sizeof(idt) - 1, (uintptr_t)idt};

    /* The new GDT, its code segment through a far return, data segments
     * and the TSS; FS and GS stay null, their bases in MSRs. */
    __asm__ volatile("lgdt %0\n"
                     "pushq %1\n"
                     "leaq 1f(%%rip), %%rax\n"
                     "pushq %%rax\n"
                     "lretq\n"
                     "1: movw %w2, %%ds\n"
                     "movw %w2, %%es\n"
                     "movw %w2, %%ss\n"
                     "movw %w3, %%fs\n"
                     "movw %w3, %%gs\n"
                     "ltr %w4\n"
                     "lidt %5"
                     :
                     : "m"(gdtr), "i"(X86_KERNEL_CS), "r"(X86_KERNEL_DS), "r"(0), "r"(X86_TSS),
                       "m"(idtr)
                     : "rax", "memory");
    x86_wrmsr(MSR_GS_BASE, (uintptr_t)cpu);
    x86_wrmsr(MSR_KERNEL_GS_BASE, 0);
    x86_wrmsr(MSR_FS_BASE, 0);
    x86_wrmsr(MSR_EFER, x86_rdmsr(MSR_EFER) | EFER_SCE | EFER_LME | EFER_NXE);
    x86_wrmsr(MSR_STAR, (uint64_t)(X86_KERNEL_DS) << 48 | (uint64_t)X86_KERNEL_CS << 32);
    extern char x86_syscall_entry[];
    x86_wrmsr(MSR_LSTAR, (uintptr_t)x86_syscall_entry);
    x86_wrmsr(MSR_SFMASK, 0x44700); /* IF, TF, DF, NT, AC */
    x86_control_setup();
}

/* The registers entry.S pushed, then the vector, the error code and the
 * CPU's frame. */
struct x86_fault {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8, rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t vector, error, rip, cs, rflags, rsp, ss;
};

_Noreturn void x86_kernel_fault(const struct x86_fault *f) {
    /* The fault may have hit cpu_user_run after its SWAPGS. */
    uintptr_t gs = (uintptr_t)x86_rdmsr(MSR_GS_BASE);
    if (gs < (uintptr_t)cpu_records || gs >= (uintptr_t)(cpu_records + CPU_MAX))
        __asm__ volatile("swapgs" ::: "memory");
    x86_fault_report((unsigned)f->vector, f->error, f->rip, f->rsp);
}

void user_runtime_save(struct user_runtime *r) {
    __asm__ volatile("fxsave64 %0" : "=m"(r->fxsave));
    r->valid = 1;
}

void user_runtime_restore(const struct user_runtime *r) {
    const unsigned char *image = r->valid ? r->fxsave : x86_fxsave_reset;
    __asm__ volatile("fxrstor64 %0" : : "m"(*(const unsigned char (*)[512])image));
    x86_wrmsr(MSR_FS_BASE, r->thread_pointer);
}
