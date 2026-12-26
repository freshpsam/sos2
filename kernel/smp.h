#ifndef SOS2_SMP_H
#define SOS2_SMP_H
#include "process/process.h"
#include "memory/vm.h"
#include "arch/smp.h"
#define CPU_MAX         ARCH_CPU_MAX
#define CPU_STACK_BYTES (8 * 4096)

enum cpu_state { CPU_OFF, CPU_STARTING, CPU_IDLE, CPU_FAILED, CPU_ASLEEP };

/* What a CPU runs: one thread's slice of user time, then whatever that
 * thread's trap asks of the kernel (kernel/process/process.c). The
 * scheduler fills space, context, runtime and budget, which the CPU loads
 * and arms its timer for. A trap leaves the registers in trap; the thread's
 * other state stays in the CPU, and the timer runs on, while the same
 * thread goes on, and the scheduler takes that state into runtime
 * (user_runtime_save) when the thread leaves the CPU. The CPU tells the
 * time of each trap and the time since the last one, or since the slice
 * began: the thread's, its calls on this CPU included. On ARM the slices
 * are cached memory, as the records are not. */
struct cpu_slice {
    const struct vm_space *space;
    struct user_context context;
    struct user_runtime runtime;
    struct cpu_trap trap;
    uint32_t budget;
    bool active; /* In user mode: a trap then is the thread's. */
    uint64_t now, elapsed;
};

/* kernel_sp is the assembly ABI at offset zero, and on arm64, x64 and x86
 * exception_sp, the top of the CPU's exception stack, at
 * ARCH_CPU_EXCEPTION_SP; on x64 and x86 self, the record's own address,
 * follows at ARCH_CPU_SELF (arch/x64/include/arch/smp.h), and the record
 * holds the slice, whose trap entry.S fills at ARCH_CPU_TRAP. On ARM the
 * records are shareable, uncached RAM: a starting CPU reads and writes its
 * own before its caches are on. A CPU changes its own state. serving is set
 * once the CPU takes threads, and from then on a failure of the CPU stops
 * the system; failure says why it failed. */
struct cpu_record {
    uintptr_t kernel_sp;
#if defined(__aarch64__) || defined(__x86_64__) || defined(__i386__)
    uintptr_t exception_sp;
#endif
#if defined(__x86_64__) || defined(__i386__)
    struct cpu_record *self;
#endif
    unsigned index, mpidr;
    uint32_t state;
    uint32_t nudged; /* cpu_nudge: threads may be ready for it */
    bool mmu_enabled; /* ARM: translation was on, so its next start ends a standby */
#if defined(__x86_64__) || defined(__i386__)
    struct cpu_slice slice;
#endif
    uint32_t serving;
    const char *failure;
};
extern struct cpu_record cpu_records[CPU_MAX];
#if defined(__x86_64__) || defined(__i386__)
#define CPU_SLICE(cpu) (&(cpu)->slice)
#else
extern struct cpu_slice cpu_slices[CPU_MAX];
#define CPU_SLICE(cpu) (&cpu_slices[(cpu)->index])
#endif
extern unsigned char cpu_stacks[CPU_MAX - 1][CPU_STACK_BYTES];
#ifdef __aarch64__
extern unsigned char arm_exception_stacks[CPU_MAX][ARCH_EXCEPTION_STACK_BYTES];
#endif

/* A word that CPUs tell each other: whoever loads it sees all that its
 * publisher wrote before it. x86 orders ordinary loads and stores itself.
 * ARM's barriers are ARMv7's, which serve every board: the ARM32 QEMU kernel
 * targets the Cortex-A15, which has no ARMv8 LDA/STL instructions, and
 * AArch64 has them too; the event wakes the CPUs that wait in WFE. */
static inline uint32_t cpu_load(const uint32_t *p) {
#if defined(__x86_64__) || defined(__i386__)
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
#else
    uint32_t value = __atomic_load_n(p, __ATOMIC_RELAXED);
    __asm__ volatile("dmb ish" ::: "memory");
    return value;
#endif
}

static inline void cpu_publish(uint32_t *p, uint32_t value) {
#if defined(__x86_64__) || defined(__i386__)
    __atomic_store_n(p, value, __ATOMIC_RELEASE);
#else
    __asm__ volatile("dmb ish" ::: "memory");
    __atomic_store_n(p, value, __ATOMIC_RELAXED);
    __asm__ volatile("dsb sy\n sev" ::: "memory");
#endif
}

void smp_init(const struct platform_devices *);
unsigned smp_online(void); /* Bit mask; bit zero is always the boot CPU. */
/* Why a CPU that took threads has failed, or null: its kernel trap, or the
 * panic it left to CPU 0, which stops the system with it. A CPU that failed
 * before it took threads is only left out. */
const char *cpu_failure(unsigned cpu);
/* On CPU 0: stops the system with the first other CPU's failure, if any
 * (kernel/platform.c). */
void smp_stop_on_failure(void);
/* From a CPU other than 0: marks it failed with message, for CPU 0 to
 * report. The CPU then never lets go of a lock it holds. */
void cpu_mark_failed(const char *message);
/* The other CPUs run threads by themselves: each takes its next thread from
 * the scheduler (process_slice_begin), runs it, handles its trap
 * (process_slice_end) and goes on with that thread or another, until none
 * is ready; then it waits for cpu_nudge, which any CPU calls for it once
 * one is. CPU 0 runs threads only while it is alone: cpu_run_local takes
 * one slice, runs it and returns. */
void cpu_nudge(unsigned cpu);
void cpu_run_local(void);
/* A CPU that has started, in its loop: it takes threads from here on, and
 * rests, by its architecture's means, until its next nudge. */
_Noreturn void cpu_serve(struct cpu_record *cpu);
void cpu_rest(struct cpu_record *cpu);
void arm_secondary_entry(void);
#ifdef SOS2_CPU_SLEEP
/* Asks the other CPUs to sleep (ASLEEP) once they have no thread to run,
 * until arm_smp_wake, which waits up to 0.2 s for them to be IDLE again. A
 * CPU not back by then is not counted online until it is: CPU 0 runs pages
 * while no other is. */
void arm_smp_sleep(void);
void arm_smp_wake(void);
#endif
#ifdef SOS2_BOARD_GTA7LITE
/* In standby, from CPU 0's loop: cuts the power of CPUs that have gone to
 * sleep since (boards/gta7lite/cpu_power.c). */
void arm_smp_standby_poll(void);
#endif
_Noreturn void arm_cpu_secondary(struct cpu_record *);
#endif
