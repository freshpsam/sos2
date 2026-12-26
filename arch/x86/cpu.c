#include "x64/x86.h"

/* Each CPU's descriptor tables and system registers, and the kernel's
 * faults, as arch/x64/cpu.c in 32-bit protected mode (the boot CPU's start:
 * arch/x64/x86.c). Each CPU's GDT holds the flat kernel code and data, the
 * user's data and code (x64's selectors), its TSS, whose ESP0 is its
 * exception stack, a data segment based at its struct cpu_record (the
 * kernel's GS, in place of x64's GS base), the running thread's TLS segment
 * (the user's GS, based at the thread pointer) and a second TSS, which a
 * double fault's task gate switches to: on the CPU's fatal stack, so that a
 * kernel stack overflow stops the kernel with a message rather than
 * resetting the machine. One IDT serves every CPU; system calls come through
 * INT 0x80, the one gate user mode may use.
 * https://www.intel.com/content/www/us/en/developer/articles/technical/intel-sdm.html */
enum { GDT_ENTRIES = 9 };

struct tss {
    uint16_t link, reserved0;
    uint32_t esp0;
    uint16_t ss0, reserved1;
    uint32_t esp1;
    uint16_t ss1, reserved2;
    uint32_t esp2;
    uint16_t ss2, reserved3;
    uint32_t cr3, eip, eflags, eax, ecx, edx, ebx, esp, ebp, esi, edi;
    uint16_t es, reserved4, cs, reserved5, ss, reserved6, ds, reserved7, fs, reserved8, gs,
        reserved9, ldt, reserved10, trap, iomap;
};

_Static_assert(sizeof(struct tss) == 104, "TSS");

struct gate {
    uint16_t offset0, selector;
    uint8_t zero, type;
    uint16_t offset1;
};

_Static_assert(sizeof(struct gate) == 8, "IDT gate");

static struct tss tss[CPU_MAX] __attribute__((aligned(64)));
static struct tss fault_tss[CPU_MAX] __attribute__((aligned(64)));
static uint64_t gdt[CPU_MAX][GDT_ENTRIES] __attribute__((aligned(64)));
static struct gate idt[256] __attribute__((aligned(4096)));

/* Interrupt gates (interrupts masked) to entry.S's stubs, the system call's
 * open to user mode; the double fault's a task gate. */
void x86_idt_init(void) {
    for (unsigned v = 0; v < 256; ++v) {
        uintptr_t entry = (uintptr_t)(x86_trap_stubs + 16 * v);
        idt[v] = (struct gate){.offset0 = (uint16_t)entry,
                               .selector = X86_KERNEL_CS,
                               .type = v == X86_SYSCALL_VECTOR ? 0xee : 0x8e,
                               .offset1 = (uint16_t)(entry >> 16)};
    }
    idt[8] = (struct gate){.selector = X86_FAULT_TSS, .type = 0x85};
}

/* A flat 4 GiB segment based at base, with the access byte given (accessed
 * already, so that the CPU never writes the descriptor back). */
static uint64_t segment(uint32_t base, uint8_t access) {
    return 0xffffull | (uint64_t)(base & 0xffffff) << 16 | (uint64_t)(access | 1) << 40 |
           0xcull << 52 | 0xfull << 48 | (uint64_t)(base >> 24) << 56;
}

/* An available 32-bit TSS's descriptor. */
static uint64_t task_segment(const struct tss *t) {
    uint32_t base = (uintptr_t)t;
    return (sizeof(struct tss) - 1) | (uint64_t)(base & 0xffffff) << 16 | 0x89ull << 40 |
           (uint64_t)(base >> 24) << 56;
}

void x86_double_fault(void); /* entry.S */

void x86_cpu_setup(struct cpu_record *cpu) {
    unsigned i = cpu->index;
    tss[i] =
        (struct tss){.esp0 = cpu->exception_sp, .ss0 = X86_KERNEL_DS, .iomap = sizeof(struct tss)};
    uint32_t cr3;
    __asm__ volatile("movl %%cr3, %0" : "=r"(cr3));
    /* The double fault's task: the tables in use as the CPU starts (boot.S's,
     * which map everything, on the boot CPU; vm_init's on the others), the
     * kernel's segments, the fatal stack and interrupts masked. */
    fault_tss[i] = (struct tss){.esp0 = cpu->exception_sp,
                                .ss0 = X86_KERNEL_DS,
                                .cr3 = cr3,
                                .eip = (uintptr_t)x86_double_fault,
                                .eflags = 2,
                                .esp = (uintptr_t)(x86_fatal_stacks[i] + X86_FATAL_STACK_BYTES),
                                .es = X86_KERNEL_DS,
                                .cs = X86_KERNEL_CS,
                                .ss = X86_KERNEL_DS,
                                .ds = X86_KERNEL_DS,
                                .gs = X86_CPU_GS,
                                .iomap = sizeof(struct tss)};
    gdt[i][0] = 0;
    gdt[i][1] = segment(0, 0x9a); /* kernel code */
    gdt[i][2] = segment(0, 0x92); /* kernel data */
    gdt[i][3] = segment(0, 0xf2); /* user data */
    gdt[i][4] = segment(0, 0xfa); /* user code */
    gdt[i][5] = task_segment(&tss[i]);
    gdt[i][6] = segment((uintptr_t)cpu, 0x92);
    gdt[i][7] = segment(0, 0xf2);
    gdt[i][8] = task_segment(&fault_tss[i]);

    struct __attribute__((packed)) {
        uint16_t limit;
        uint32_t base;
    } gdtr = {sizeof(gdt[i]) - 1, (uintptr_t)gdt[i]}, idtr = {sizeof(idt) - 1, (uintptr_t)idt};

    /* The new GDT, its code segment through a far jump, data segments, the
     * CPU's own GS and the TSS. */
    __asm__ volatile("lgdt %0\n"
                     "ljmp %1, $1f\n"
                     "1: movw %w2, %%ds\n"
                     "movw %w2, %%es\n"
                     "movw %w2, %%ss\n"
                     "movw %w3, %%fs\n"
                     "movw %w4, %%gs\n"
                     "ltr %w5\n"
                     "lidt %6"
                     :
                     : "m"(gdtr), "i"(X86_KERNEL_CS), "r"(X86_KERNEL_DS), "r"(0), "r"(X86_CPU_GS),
                       "r"(X86_TSS), "m"(idtr)
                     : "memory");
    if (x86_features.nx) x86_wrmsr(MSR_EFER, x86_rdmsr(MSR_EFER) | EFER_NXE);
    x86_control_setup();
}

/* The registers entry.S pushed, then the vector, the error code and the
 * CPU's frame; a kernel-mode fault's frame ends at eflags. */
struct x86_fault {
    uint32_t ebp, edi, esi, edx, ecx, ebx, eax;
    uint32_t vector, error, eip, cs, eflags;
};

/* entry.S has loaded the kernel's segments. The CPU pushes no stack pointer
 * in kernel mode: it was where the frame ends. */
_Noreturn void x86_kernel_fault(const struct x86_fault *f) {
    x86_fault_report(f->vector, f->error, f->eip, (uintptr_t)(f + 1));
}

/* The double fault's task, on the CPU's fatal stack: what faulted is the
 * state the task switch saved in the CPU's own TSS. */
_Noreturn void x86_double_fault_report(void) {
    const struct tss *t = &tss[arch_cpu_affinity()];
    x86_fault_report(8, 0, t->eip, t->esp);
}

void user_runtime_save(struct user_runtime *r) {
    __asm__ volatile("fxsave %0" : "=m"(r->fxsave));
    r->valid = 1;
}

/* The thread's TLS segment, which entry.S loads into GS as it enters user
 * mode, on this CPU's GDT. */
void user_runtime_restore(const struct user_runtime *r) {
    const unsigned char *image = r->valid ? r->fxsave : x86_fxsave_reset;
    __asm__ volatile("fxrstor %0" : : "m"(*(const unsigned char (*)[512])image));
    gdt[arch_cpu_affinity()][X86_USER_TLS >> 3] = segment(r->thread_pointer, 0xf2);
}
