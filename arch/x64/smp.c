#include "x86.h"
#include "machine.h"
#include "boot_progress.h"
#include "platform.h"
#include "spinlock.h"
#include <stddef.h>

/* The CPUs' records, as arch/arm32/smp.c keeps them: each CPU takes its
 * threads from the scheduler and runs them until none is ready. x86 orders
 * ordinary stores and loads itself, so publishing is a release store. A CPU
 * with nothing to run polls for a nudge for a short while, then halts with
 * interrupts on, and a nudge sends a wake IPI only to a CPU halted
 * (halted[]), so that idle CPUs leave their host cores to others under KVM.
 * Secondary CPUs start through INIT-SIPI-SIPI at the real-mode trampoline
 * (boot.S), with APIC IDs from ACPI's MADT. arch/x86 builds this file too. */
struct cpu_record cpu_records[CPU_MAX];
unsigned char cpu_stacks[CPU_MAX - 1][CPU_STACK_BYTES] __attribute__((aligned(4096)));
struct cpu_boot_record x86_cpu_boot[CPU_MAX];

_Static_assert(sizeof(struct cpu_boot_record) == 4 * sizeof(uintptr_t),
               "secondary boot assembly record");
_Static_assert(offsetof(struct cpu_record, kernel_sp) == 0, "per-CPU continuation ABI");
_Static_assert(offsetof(struct cpu_record, exception_sp) == ARCH_CPU_EXCEPTION_SP,
               "exception stack ABI");
_Static_assert(offsetof(struct cpu_record, self) == ARCH_CPU_SELF, "record ABI");
_Static_assert(offsetof(struct cpu_record, index) == ARCH_CPU_INDEX, "index ABI");
_Static_assert(offsetof(struct cpu_record, slice.trap) == ARCH_CPU_TRAP, "trap ABI");
_Static_assert(offsetof(struct cpu_record, slice.runtime) % 16 == 0, "FXSAVE alignment");

static unsigned online_mask = 1;
static uint32_t halted[CPU_MAX];

static uint32_t load(const uint32_t *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }

static void publish(uint32_t *p, uint32_t value) { __atomic_store_n(p, value, __ATOMIC_RELEASE); }

unsigned smp_online(void) { return online_mask; }

const char *cpu_failure(unsigned cpu) {
    if (cpu >= CPU_MAX) return 0;
    struct cpu_record *record = &cpu_records[cpu];
    if (!load(&record->serving) || load(&record->state) != CPU_FAILED) return 0;
    return record->failure ? record->failure : "secondary CPU kernel exception";
}

void cpu_mark_failed(const char *message) {
    if (!arch_cpu_affinity()) return;
    struct cpu_record *cpu = arch_cpu_local();
    cpu->failure = message;
    publish(&cpu->state, CPU_FAILED);
}

/* The flag, then halted[]: a CPU either sees the nudge before it halts, or
 * is seen halted and woken. */
void cpu_nudge(unsigned id) {
    if (!id || id >= CPU_MAX) return;
    struct cpu_record *cpu = &cpu_records[id];
    __atomic_store_n(&cpu->nudged, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&halted[id], __ATOMIC_SEQ_CST))
        x86_send_ipi(cpu->mpidr, 0x4000 | X86_WAKE_VECTOR);
}

void cpu_user_run(const struct user_context *context); /* entry.S */

/* Each CPU's last user space and the mapping epoch it ran at. tlb_epoch holds
 * the epoch whose translations a secondary CPU may hold (0 while entering a
 * space, UINT64_MAX once vm_leave has dropped user translations): see
 * vm_tlb_quiescent. */
static const struct vm_space *last_space[CPU_MAX];
static uint64_t last_epoch[CPU_MAX];
#ifndef __i386__
static uint64_t tlb_epoch[CPU_MAX];

static void tlb_epoch_set(unsigned id, uint64_t value, int order) {
    if (id) __atomic_store_n(&tlb_epoch[id], value, order);
}

bool vm_tlb_quiescent(uint64_t target_epoch) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (unsigned i = 1; i < CPU_MAX; ++i)
        if ((online_mask & (1u << i)) &&
            __atomic_load_n(&tlb_epoch[i], __ATOMIC_ACQUIRE) < target_epoch)
            return false;
    return true;
}
#else
static void tlb_epoch_set(unsigned id, uint64_t value, int order) {
    (void)id;
    (void)value;
    (void)order;
}

bool vm_tlb_quiescent(uint64_t target_epoch) {
    (void)target_epoch;
    return true;
}
#endif

/* As arch/arm32/smp.c's: the CPU's slice, then what the scheduler makes of
 * each trap, which entry.S saved in the slice: the same thread again, still
 * in its space, with its runtime in the CPU and the slice's timer running,
 * or another's slice. A timer that fires during a call stays pending and
 * interrupts the thread's next instruction, or the next thread's first. */
static void run(struct cpu_record *cpu, bool chain) {
    unsigned id = cpu->index;
    struct cpu_slice *slice = &cpu->slice;
    for (enum cpu_next next = CPU_NEXT_THREAD; next == CPU_NEXT_THREAD;) {
        const struct vm_space *space = slice->space;
        tlb_epoch_set(id, 0, __ATOMIC_SEQ_CST);
        uint64_t epoch = vm_epoch();
        /* As on ARM: code can be replaced after a Close, or made executable
         * on another core (both advance the epoch); anything but the same
         * space at the same epoch flushes its translations. */
        bool flush = space != last_space[id] || epoch != last_epoch[id];
        vm_enter(space, flush);
        last_space[id] = space;
        last_epoch[id] = epoch;
        tlb_epoch_set(id, epoch, __ATOMIC_RELEASE);
        struct user_context *context = &slice->context;
        user_runtime_restore(&slice->runtime);
        timer_arm_us(slice->budget);
        uint64_t start = time_us();
        do {
            uint64_t cur = vm_epoch();
            if (cur != last_epoch[id]) {
                vm_enter(space, true);
                last_epoch[id] = cur;
                tlb_epoch_set(id, cur, __ATOMIC_RELEASE);
            }
            arch_user_stack_check(context);
            slice->active = true;
            cpu_user_run(context);
            slice->active = false;
            slice->now = time_us();
            slice->elapsed = slice->now - start;
            start = slice->now;
            next = process_slice_end(id, slice, chain);
            context = &slice->trap.context;
        } while (next == CPU_NEXT_SAME);
        /* The timer's own trap stopped it. */
        if (slice->trap.vector != 6) timer_stop(false);
    }
    if (id) {
        vm_leave();
        last_space[id] = 0;
        tlb_epoch_set(id, UINT64_MAX, __ATOMIC_RELEASE);
    }
}

void cpu_run_local(void) {
    if (process_slice_begin(0, &cpu_records[0].slice)) run(&cpu_records[0], false);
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
        *decimal(stpcpy(text, "unexpected trap, vector "), vector) = 0;
        if (cpu->index) x86_cpu_failed(cpu, text);
        panic(text);
    }
    if (vector == X86_TIMER_VECTOR) timer_stop(true);
}

_Noreturn void x86_cpu_failed(struct cpu_record *cpu, const char *failure) {
    cpu->failure = failure;
    publish(&cpu->state, CPU_FAILED);
    for (;;) __asm__ volatile("cli\n hlt");
}

/* A CPU with no thread to run waits for cpu_nudge: it polls for about
 * 50 us, then halts until the wake IPI. */
static void rest(struct cpu_record *cpu) {
    uint64_t until = x86_rdtsc() + x86_tsc_frequency / 20000;
    while (!load(&cpu->nudged)) {
        if (x86_rdtsc() < until) {
            __asm__ volatile("pause");
            continue;
        }
        __atomic_store_n(&halted[cpu->index], 1, __ATOMIC_SEQ_CST);
        if (!__atomic_load_n(&cpu->nudged, __ATOMIC_SEQ_CST))
            __asm__ volatile("sti\n hlt\n cli" ::: "memory");
        __atomic_store_n(&halted[cpu->index], 0, __ATOMIC_RELAXED);
    }
    publish(&cpu->nudged, 0);
}

/* A secondary CPU, from boot.S on its own stack and the kernel's tables. */
_Noreturn void x86_cpu_secondary(struct cpu_record *cpu) {
    x86_cpu_setup(cpu);
    if (!vm_secondary_init()) x86_cpu_failed(cpu, 0);
    cpu->mmu_enabled = true;
    if (!timer_secondary_init()) x86_cpu_failed(cpu, 0);
    last_space[cpu->index] = 0;
    tlb_epoch_set(cpu->index, UINT64_MAX, __ATOMIC_RELEASE);
    user_runtime_init();
    publish(&cpu->state, CPU_IDLE);
    publish(&cpu->serving, 1);
    for (;;) {
        if (process_slice_begin(cpu->index, &cpu->slice)) run(cpu, true);
        rest(cpu);
    }
}

void smp_init(const struct platform_devices *devices) {
    struct cpu_record *boot = &cpu_records[0];
    uint32_t boot_id = x86_apic_id();
    boot->mpidr = boot_id;
    boot->state = CPU_IDLE;
    boot->mmu_enabled = true;
    for (unsigned i = 0; i < CPU_MAX; ++i) {
        x86_cpu_boot[i].mpidr = UINT32_MAX;
        tlb_epoch_set(i, UINT64_MAX, __ATOMIC_RELAXED);
    }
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
        for (unsigned attempt = 0; attempt < 2 && load(&cpu->state) == CPU_STARTING; ++attempt) {
            x86_send_ipi(id, X86_IPI_STARTUP(X86_TRAMPOLINE >> 12));
            delay_us(200);
        }
        uint64_t start = time_us();
        for (unsigned polls = 0; load(&cpu->state) == CPU_STARTING && time_us() - start < 1000000;)
            if (!(++polls & 1023)) boot_progress_poll();
        if (load(&cpu->state) == CPU_IDLE) online_mask |= 1u << next;
        ++next; /* Late arrivals retain private stacks and are never reused. */
    }
}
