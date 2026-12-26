#include "smp.h"
#include "machine.h"
#include "platform.h"
#include <stddef.h>

/* What every CPU does for the scheduler. How the CPUs start, rest and are
 * woken is each architecture's own (arch/arm/smp.c, arch/x64/smp.c). */
struct cpu_record cpu_records[CPU_MAX];
unsigned char cpu_stacks[CPU_MAX - 1][CPU_STACK_BYTES] __attribute__((aligned(4096)));
_Static_assert(offsetof(struct cpu_record, kernel_sp) == 0, "per-CPU continuation ABI");

const char *cpu_failure(unsigned cpu) {
    if (cpu >= CPU_MAX) return 0;
    struct cpu_record *record = &cpu_records[cpu];
    /* CPU 0 asks every turn: the rare answer first, without a barrier. */
    if (__atomic_load_n(&record->state, __ATOMIC_RELAXED) != CPU_FAILED) return 0;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (!cpu_load(&record->serving)) return 0;
    return record->failure ? record->failure : "secondary CPU kernel exception";
}

void cpu_mark_failed(const char *message) {
    struct cpu_record *cpu = arch_cpu_local();
    if (!cpu || !cpu->index) return;
    cpu->failure = message;
    cpu_publish(&cpu->state, CPU_FAILED);
}

/* Each CPU's last user space and the mapping epoch it ran at. */
static const struct vm_space *last_space[CPU_MAX];
static uint64_t last_epoch[CPU_MAX];

#ifdef __x86_64__
/* The epoch whose translations a CPU other than 0 may hold: 0 while it enters
 * a space, UINT64_MAX once vm_leave has dropped them (vm_tlb_quiescent). */
static uint64_t tlb_epoch[CPU_MAX];

static void tlb_epoch_set(unsigned id, uint64_t value, int order) {
    if (id) __atomic_store_n(&tlb_epoch[id], value, order);
}

bool vm_tlb_quiescent(uint64_t target_epoch) {
    unsigned online = smp_online();
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (unsigned i = 1; i < CPU_MAX; ++i)
        if ((online & (1u << i)) &&
            __atomic_load_n(&tlb_epoch[i], __ATOMIC_ACQUIRE) < target_epoch)
            return false;
    return true;
}
#else
static void tlb_epoch_set(unsigned, uint64_t, int) {}
#endif

/* Runs the CPU's slice, then what the scheduler makes of each trap: the
 * same thread again, still in its space, or another's slice. While the same
 * thread goes on, the CPU keeps its runtime and the slice's timer keeps
 * running: the kernel uses no register of the runtime and runs masked, so
 * a timer that fires during a call interrupts the thread's next
 * instruction. The scheduler leaves the space (vm_leave) before it gives
 * the thread up, so that a CPU no longer counted as running a process never
 * uses its root: only then may CPU 0 unmap or reclaim its pages. */
static void run(struct cpu_record *cpu, bool chain) {
    unsigned id = cpu->index;
    struct cpu_slice *slice = CPU_SLICE(cpu);
    for (enum cpu_next next = CPU_NEXT_THREAD; next == CPU_NEXT_THREAD;) {
        const struct vm_space *space = slice->space;
        tlb_epoch_set(id, 0, __ATOMIC_SEQ_CST);
        uint64_t epoch = vm_epoch();
        /* Code can be replaced after a Close, or made executable by mprotect
         * on another core (both advance the epoch). On ARM, re-entering the
         * same space at the same epoch keeps its TLB entries, I-cache and
         * branch history; anything else flushes them, which also separates
         * pages' branch predictor state. */
        vm_enter(space, space != last_space[id] || epoch != last_epoch[id]);
        last_space[id] = space;
        last_epoch[id] = epoch;
        tlb_epoch_set(id, epoch, __ATOMIC_RELEASE);
        struct user_context *context = &slice->context;
        user_runtime_restore(&slice->runtime);
        timer_arm_us(slice->budget);
        uint64_t start = time_us();
        do {
            /* What other CPUs took from the space since. */
            if (!ARCH_TLB_BROADCAST && (epoch = vm_epoch()) != last_epoch[id]) {
                vm_enter(space, true);
                last_epoch[id] = epoch;
                tlb_epoch_set(id, epoch, __ATOMIC_RELEASE);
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
    if (!ARCH_TLB_BROADCAST && id) {
        vm_leave();
        last_space[id] = 0;
        tlb_epoch_set(id, UINT64_MAX, __ATOMIC_RELEASE);
    }
}

void cpu_run_local(void) {
    if (process_slice_begin(0, CPU_SLICE(&cpu_records[0]))) run(&cpu_records[0], false);
}

_Noreturn void cpu_serve(struct cpu_record *cpu) {
    /* TLBs, caches and branch history start empty after power-up. */
    last_space[cpu->index] = 0;
    tlb_epoch_set(cpu->index, UINT64_MAX, __ATOMIC_RELEASE);
    user_runtime_init();
    cpu_publish(&cpu->state, CPU_IDLE);
    cpu_publish(&cpu->serving, 1);
    for (;;) {
        if (process_slice_begin(cpu->index, CPU_SLICE(cpu))) run(cpu, true);
        cpu_rest(cpu);
    }
}
