#include "x86.h"
#include "machine.h"
#include "board.h"
#include "platform.h"
#include "spinlock.h"
#include <stddef.h>

/* How x86's CPUs start, rest and are woken; kernel/smp.c has their loop. A
 * CPU with nothing to run polls for a nudge for a short while, then halts
 * with interrupts on, and a nudge sends a wake IPI only to a CPU halted
 * (halted[]), so that idle CPUs leave their host cores to others under KVM.
 * Secondary CPUs start through INIT-SIPI-SIPI at the real-mode trampoline
 * (boot.S), with APIC IDs from ACPI's MADT. arch/x86 builds this file too. */
struct cpu_boot_record x86_cpu_boot[CPU_MAX];

_Static_assert(sizeof(struct cpu_boot_record) == 4 * sizeof(uintptr_t),
               "secondary boot assembly record");
_Static_assert(offsetof(struct cpu_record, exception_sp) == ARCH_CPU_EXCEPTION_SP,
               "exception stack ABI");
_Static_assert(offsetof(struct cpu_record, self) == ARCH_CPU_SELF, "record ABI");
_Static_assert(offsetof(struct cpu_record, index) == ARCH_CPU_INDEX, "index ABI");
_Static_assert(offsetof(struct cpu_record, slice.trap) == ARCH_CPU_TRAP, "trap ABI");
_Static_assert(offsetof(struct cpu_record, slice.runtime) % 16 == 0, "FXSAVE alignment");

static unsigned online_mask = 1;
static uint32_t halted[CPU_MAX];

unsigned smp_online(void) { return online_mask; }

/* The flag, then halted[]: a CPU either sees the nudge before it halts, or
 * is seen halted and woken. */
void cpu_nudge(unsigned id) {
    if (!id || id >= CPU_MAX) return;
    struct cpu_record *cpu = &cpu_records[id];
    __atomic_store_n(&cpu->nudged, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&halted[id], __ATOMIC_SEQ_CST))
        x86_send_ipi(cpu->mpidr, 0x4000 | X86_WAKE_VECTOR);
}

/* A trap from user mode, which entry.S saved in the CPU's slice.
 * The kernel takes no external interrupt but its timer. */
void x86_trap_dispatch(struct cpu_trap *trap) {
    struct cpu_record *cpu = arch_cpu_local();
    unsigned vector = arch_trap_vector(trap);
    if (!cpu->slice.active || !arch_trap_from_user(trap) ||
        (vector >= 32 && vector != X86_TIMER_VECTOR)) {
        static char texts[CPU_MAX][48];
        char *text = texts[cpu->index < CPU_MAX ? cpu->index : 0];
        decimal(stpcpy(text, "unexpected trap, vector "), vector);
        if (cpu->index) x86_cpu_failed(cpu, text);
        panic(text);
    }
    if (vector == X86_TIMER_VECTOR) timer_stop(true);
}

_Noreturn void x86_cpu_failed(struct cpu_record *cpu, const char *failure) {
    cpu->failure = failure;
    cpu_publish(&cpu->state, CPU_FAILED);
    for (;;) __asm__ volatile("cli\n hlt");
}

/* A CPU with no thread to run waits for cpu_nudge: it polls for about
 * 50 us, then halts until the wake IPI. */
void cpu_rest(struct cpu_record *cpu) {
    uint64_t until = x86_rdtsc() + x86_tsc_frequency / 20000;
    while (!cpu_load(&cpu->nudged)) {
        if (x86_rdtsc() < until) {
            __asm__ volatile("pause");
            continue;
        }
        __atomic_store_n(&halted[cpu->index], 1, __ATOMIC_SEQ_CST);
        if (!__atomic_load_n(&cpu->nudged, __ATOMIC_SEQ_CST))
            __asm__ volatile("sti\n hlt\n cli" ::: "memory");
        __atomic_store_n(&halted[cpu->index], 0, __ATOMIC_RELAXED);
    }
    cpu_publish(&cpu->nudged, 0);
}

/* A secondary CPU, from boot.S on its own stack and the kernel's tables. */
_Noreturn void x86_cpu_secondary(struct cpu_record *cpu) {
    x86_cpu_setup(cpu);
    if (!timer_secondary_init()) x86_cpu_failed(cpu, 0);
    cpu_serve(cpu);
}

void smp_init(const struct platform_devices *devices) {
    struct cpu_record *boot = &cpu_records[0];
    uint32_t boot_id = x86_apic_id();
    boot->mpidr = boot_id;
    boot->state = CPU_IDLE;
    for (unsigned i = 0; i < CPU_MAX; ++i) x86_cpu_boot[i].mpidr = UINT32_MAX;
    if (devices->cpu_count < 2) return;
    /* The trampoline, with the kernel's root in its last word. */
    x86_trampoline_page(true);
    memcpy((void *)X86_TRAMPOLINE, x86_trampoline, (size_t)(x86_trampoline_end - x86_trampoline));
    uint32_t root = (uint32_t)x86_kernel_root();
    memcpy((unsigned char *)X86_TRAMPOLINE + (x86_trampoline_root - x86_trampoline), &root,
           sizeof(root));
    x86_trampoline_page(false);
    spinlocks_enable();
    unsigned next = 1;
    for (unsigned i = 0; i < devices->cpu_count && next < CPU_MAX; ++i) {
        uint32_t id = devices->cpu_mpidr[i];
        if (id == boot_id || id > 255) continue; /* boot.S finds records by an 8-bit ID */
        struct cpu_record *cpu = &cpu_records[next];
        *cpu = (struct cpu_record){
            .index = next,
            .mpidr = id,
            .state = CPU_STARTING,
            .self = cpu,
            .exception_sp = (uintptr_t)(x86_exception_stacks[next] + ARCH_EXCEPTION_STACK_BYTES)};
        x86_cpu_boot[next] = CPU_BOOT_RECORD(id, cpu, (uintptr_t)cpu_stacks[next - 1]);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        /* The MP specification's start: INIT, 10 ms, then up to two
         * STARTUPs 200 us apart. */
        x86_send_ipi(id, X86_IPI_INIT);
        delay_us(10000);
        for (unsigned attempt = 0; attempt < 2 && cpu_load(&cpu->state) == CPU_STARTING;
             ++attempt) {
            x86_send_ipi(id, X86_IPI_STARTUP(X86_TRAMPOLINE >> 12));
            delay_us(200);
        }
        uint64_t start = time_us();
        for (unsigned polls = 0;
             cpu_load(&cpu->state) == CPU_STARTING && time_us() - start < 1000000;)
            if (!(++polls & 1023)) boot_progress_poll();
        if (cpu_load(&cpu->state) == CPU_IDLE) online_mask |= 1u << next;
        ++next; /* Late arrivals retain private stacks and are never reused. */
    }
}
