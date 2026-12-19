#include "smp.h"
#include "machine.h"
#include "arm_cache.h"
#include "boot_progress.h"
#include "platform.h"
#include "spinlock.h"
#include <stddef.h>
#ifdef SOS2_BOARD_REDMI2
#include "redmi2_smp.h"
#include "redmi2_cpu_power.h"
#endif
#ifdef SOS2_BOARD_GTA7LITE
#include "gta7lite.h"
#endif
#ifdef SOS2_BOARD_NEXUS5
#include "nexus5.h"
#endif
/* The phones start their other cores themselves, through their firmware's
 * boot address and their power controllers, without PSCI. */
#ifdef SOS2_BOARD_REDMI2
#define native_prepare(boot) \
    redmi2_smp_prepare(boot, (uintptr_t)arm_secondary_entry, (uintptr_t)arm_warm_entry)
#define native_release redmi2_smp_release
#elif defined(SOS2_BOARD_NEXUS5)
#define native_prepare(boot) nexus5_smp_prepare(boot, (uintptr_t)arm_secondary_entry)
#define native_release       nexus5_smp_release
#endif

struct cpu_record cpu_records[CPU_MAX];
struct cpu_slice cpu_slices[CPU_MAX] __attribute__((section(".cpu_private")));
unsigned char cpu_stacks[CPU_MAX - 1][CPU_STACK_BYTES] __attribute__((aligned(4096)));

struct cpu_boot_record arm_cpu_boot[CPU_MAX];
_Static_assert(sizeof(struct cpu_boot_record) == 32, "secondary boot assembly record");
_Static_assert(offsetof(struct cpu_record, kernel_sp) == 0, "per-CPU continuation ABI");
#ifdef __aarch64__
unsigned char arm_exception_stacks[CPU_MAX][ARCH_EXCEPTION_STACK_BYTES]
    __attribute__((aligned(4096)));
_Static_assert(offsetof(struct cpu_record, exception_sp) == ARCH_CPU_EXCEPTION_SP,
               "exception stack ABI");
#define EXCEPTION_SP(cpu) ((uintptr_t)(arm_exception_stacks[cpu] + ARCH_EXCEPTION_STACK_BYTES))
#endif
static unsigned online_mask = 1;
#ifdef SOS2_CPU_SLEEP
static uint32_t sleep_request;
static unsigned sleepers;
#endif

/* The ARMv7 barrier form serves every board: the ARM32 QEMU kernel targets the
 * Cortex-A15, which has no ARMv8 LDA/STL instructions, and AArch64 has it too. */
static uint32_t load(const uint32_t *p) {
    uint32_t value = __atomic_load_n(p, __ATOMIC_RELAXED);
    __asm__ volatile("dmb ish" ::: "memory");
    return value;
}

static void publish(uint32_t *p, uint32_t value) {
    __asm__ volatile("dmb ish" ::: "memory");
    __atomic_store_n(p, value, __ATOMIC_RELAXED);
    __asm__ volatile("dsb sy\n sev" ::: "memory");
}

unsigned smp_online(void) { return online_mask; }

const char *cpu_failure(unsigned cpu) {
    if (cpu >= CPU_MAX) return 0;
    struct cpu_record *record = &cpu_records[cpu];
    /* CPU 0 asks every turn: the rare answer first, without a barrier. */
    if (__atomic_load_n(&record->state, __ATOMIC_RELAXED) != CPU_FAILED) return 0;
    __asm__ volatile("dmb ish" ::: "memory");
    if (!load(&record->serving)) return 0;
    return record->failure ? record->failure : "secondary CPU kernel exception";
}

void cpu_mark_failed(const char *message) {
    struct cpu_record *cpu = arch_cpu_local();
    if (!cpu || !cpu->index) return;
    cpu->failure = message;
    publish(&cpu->state, CPU_FAILED);
}

/* CPUs asleep in WFI (rest), which a nudge or a request to sleep wakes with
 * their wake-up interrupt: a CPU either sees the request before it sleeps,
 * or is seen waiting and woken. */
static uint32_t waiting[CPU_MAX];

static void wake(unsigned cpu) {
    if (load(&waiting[cpu])) timer_wake(cpu);
}

void cpu_nudge(unsigned cpu) {
    if (cpu && cpu < CPU_MAX) {
        publish(&cpu_records[cpu].nudged, 1);
        wake(cpu);
    }
}

/* Each CPU's last user space and the mapping epoch it ran at. */
static const struct vm_space *last_space[CPU_MAX];
static uint64_t last_epoch[CPU_MAX];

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
        uint64_t epoch = vm_epoch();
        /* Code can be replaced after a Close, or made executable by mprotect
         * on another core (both advance the epoch). Re-entering the same
         * space at the same epoch keeps its TLB entries, I-cache and branch
         * history; anything else flushes them, which also separates pages'
         * branch predictor state. */
        bool flush = space != last_space[id] || epoch != last_epoch[id];
        vm_enter(space, flush);
        if (flush) arm_instruction_sync();
        last_space[id] = space;
        last_epoch[id] = epoch;
        struct user_context *context = &slice->context;
        user_runtime_restore(&slice->runtime);
        timer_arm_us(slice->budget);
        uint64_t start = time_us();
        do {
            slice->active = true;
            arm_user_run(context);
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
}

void cpu_run_local(void) {
    if (process_slice_begin(0, CPU_SLICE(&cpu_records[0]))) run(&cpu_records[0], false);
}

#ifndef __aarch64__
/* The boot error screen's account of a kernel trap: its kind (process.S's
 * vector numbers), the trapped instruction, the caller's return address when
 * it came from SVC mode, the mode, and for an abort the faulting address and
 * the fault status, which locate it in kernel.elf. */
static const char *kernel_trap_text(unsigned cpu, const struct cpu_trap *trap) {
    static const char *const kinds[] = {
        "reset", "undefined instruction", "SVC", "prefetch abort", "data abort", "reserved", "IRQ",
        "FIQ"};
    static char texts[CPU_MAX][160];
    char *text = texts[cpu < CPU_MAX ? cpu : 0];
    uint32_t lr = 0;
    if ((trap->context.cpsr & 31) == 0x13)
        __asm__ volatile("mrs r12, cpsr\n cps #0x13\n mov %0, lr\n msr cpsr_c, r12"
                         : "=r"(lr)
                         :
                         : "r12", "memory");
    char *p = stpcpy(text, "exception in protected kernel: ");
    p = stpcpy(p, trap->vector < 8 ? kinds[trap->vector] : "trap");
    p = hex(stpcpy(p, " at PC "), trap->context.pc);
    p = hex(stpcpy(p, ", LR "), lr);
    p = hex(stpcpy(p, ", CPSR "), trap->context.cpsr);
    if (trap->vector == 3 || trap->vector == 4) {
        p = hex(stpcpy(p, ", address "), trap->address);
        hex(stpcpy(p, ", status "), trap->status);
    }
    return text;
}
#else
/* The boot error screen's account of a kernel trap, which is synchronous
 * (the kernel runs with D, A, I and F masked): its exception class, the
 * trapped instruction, the link register, the stack pointer that faulted,
 * PSTATE and ESR_EL1, and for an abort the faulting address, which locate it
 * in kernel.elf. */
static const char *kernel_trap_text(unsigned cpu, const struct cpu_trap *trap) {
    static const char *const kinds[64] = {
        [0x00] = "unknown instruction", [0x07] = "SIMD or FP access",
        [0x0e] = "illegal execution state", [0x15] = "SVC", [0x18] = "system instruction",
        [0x20] = "instruction abort", [0x21] = "instruction abort", [0x22] = "PC alignment fault",
        [0x24] = "data abort", [0x25] = "data abort", [0x26] = "SP alignment fault",
        [0x2f] = "SError", [0x3c] = "BRK"};
    static char texts[CPU_MAX][224];
    char *text = texts[cpu < CPU_MAX ? cpu : 0];
    unsigned class = (unsigned)(trap->status >> 26) & 63;
    /* Aborts from EL0 or EL1 alike, which FAR_EL1 locates. */
    bool abort = (class | 1) == 0x21 || class == 0x22 || (class | 1) == 0x25;
    char *p = stpcpy(text, "exception in protected kernel: ");
    p = stpcpy(p, kinds[class] ? kinds[class] : "exception");
    p = hex(stpcpy(p, " at PC "), trap->context.pc);
    p = hex(stpcpy(p, ", LR "), trap->context.r[30]);
    p = hex(stpcpy(p, ", SP "), trap->context.sp);
    p = hex(stpcpy(p, ", PSTATE "), trap->context.pstate);
    p = hex(stpcpy(p, ", ESR "), trap->status);
    if (abort) hex(stpcpy(p, ", address "), trap->address);
    return text;
}
#endif

void arm_trap_dispatch(struct cpu_trap *trap) {
    struct cpu_record *cpu = arch_cpu_local();
    struct cpu_slice *slice = cpu ? CPU_SLICE(cpu) : 0;
    if (!slice || !slice->active || !arch_trap_from_user(trap)) {
        unsigned index = cpu ? cpu->index : 0;
        if (cpu && cpu->index) {
            slice->trap = *trap;
            cpu_mark_failed(kernel_trap_text(index, trap));
            for (;;) __asm__ volatile("wfe");
        }
        panic(kernel_trap_text(index, trap));
    }
    if (trap->vector == 6) timer_stop(true);
    slice->trap = *trap;
}
#ifdef SOS2_CPU_SLEEP
/* Standby for the secondary CPUs: asked to (sleep_request), each goes to
 * sleep once it has no thread to run, which the scheduler sees to (no
 * process, or process_freeze). Krait clock-gates in WFI with its
 * context and local timer retained. Elsewhere, a CPU the firmware keeps on
 * waits instead; either way it is ASLEEP meanwhile, STARTING while it
 * restarts and IDLE once awake. On the Redmi 2 the wake re-sends SGI 0 to CPUs
 * still ASLEEP: one may have cleared the first just before powering down.
 * On the tablet a CPU leaves through PSCI's CPU_OFF and CPU 0 cuts its
 * power once PSCI reports it off, then restarts it with CPU_ON at the wake.
 * A CPU not back within 0.2 s is no longer counted online, so CPU 0 runs
 * pages once no worker is; one that comes back later takes threads again. */
enum { SLEEP_ATTEMPTS = 8, WAKE_US = 200000, WAKE_RETRY_US = 10000 };

static void cpu_sleep(struct cpu_record *cpu) {
    timer_stop(false);
#ifdef SOS2_BOARD_NEXUS5
    nexus5_cpu_wait_begin();
    /* WFI stops Krait's clock. The SGI wakes it immediately, with a banked
     * timer as a fallback if the interrupt was already pending at entry. */
    while (load(&sleep_request)) {
        timer_wake_clear(); /* a late rest() wake-up would end each wait */
        cpu_sleep_us(50000);
    }
    nexus5_cpu_wait_end();
#else
#ifdef SOS2_BOARD_REDMI2
    for (unsigned i = 0; i < SLEEP_ATTEMPTS && load(&sleep_request); ++i)
        redmi2_cpu_power_off(cpu->index);
#else
    if (load(&sleep_request)) gta7lite_cpu_off(); /* returns only when the firmware refuses */
#endif
    while (load(&sleep_request)) __asm__ volatile("wfe" ::: "memory");
#endif
    publish(&cpu->state, CPU_IDLE);
}

/* The request's event, or their wake-up interrupt, wakes resting CPUs
 * (rest); one running a thread sees it when it next rests. Each marks itself
 * ASLEEP, then reads the request again before it powers down (cpu_sleep),
 * and arm_smp_wake withdraws the request before it looks for sleepers: one
 * of the two sees the other. */
void arm_smp_sleep(void) {
    if (!sleepers || load(&sleep_request)) return;
    publish(&sleep_request, 1);
    for (unsigned i = 1; i < CPU_MAX; ++i)
        if (sleepers & (1u << i)) wake(i);
}

static unsigned in_state(uint32_t a, uint32_t b) {
    unsigned mask = 0;
    for (unsigned i = 1; i < CPU_MAX; ++i) {
        uint32_t state = load(&cpu_records[i].state);
        if ((online_mask & (1u << i)) && (state == a || state == b)) mask |= 1u << i;
    }
    return mask;
}

#ifdef SOS2_BOARD_GTA7LITE
void arm_smp_standby_poll(void) {
    if (!load(&sleep_request)) return;
    unsigned asleep = in_state(CPU_ASLEEP, CPU_ASLEEP) & sleepers;
    for (unsigned i = 1; i < CPU_MAX; ++i)
        if (asleep & (1u << i)) (void)gta7lite_cpu_cut(cpu_records[i].mpidr);
}
#endif

void arm_smp_wake(void) {
    if (!load(&sleep_request)) return;
#ifdef SOS2_BOARD_NEXUS5
    /* Deliver the SGI before releasing the wait. A worker then clears it
     * before publishing IDLE. A worker still entering WFI has its timer. */
    nexus5_cpu_power_wake(in_state(CPU_ASLEEP, CPU_ASLEEP));
#endif
    publish(&sleep_request, 0);
    uint64_t start = time_us();
#ifdef SOS2_BOARD_REDMI2
    uint64_t sent = 0;
#elif defined(SOS2_BOARD_GTA7LITE)
    unsigned restarted = 0;
#endif
    for (unsigned waiting = in_state(CPU_ASLEEP, CPU_STARTING); waiting;
         waiting = in_state(CPU_ASLEEP, CPU_STARTING)) {
        uint64_t now = time_us();
        if (now - start >= WAKE_US) {
            online_mask &= ~waiting;
            return;
        }
#ifdef SOS2_BOARD_REDMI2
        unsigned asleep = in_state(CPU_ASLEEP, CPU_ASLEEP);
        if (asleep && (!sent || now - sent >= WAKE_RETRY_US)) {
            redmi2_cpu_power_wake(asleep);
            sent = now;
        }
#elif defined(SOS2_BOARD_GTA7LITE)
        /* A CPU the firmware refused to turn off wakes from its wait by
         * itself; one still on its way off is restarted once it is off. */
        unsigned asleep = in_state(CPU_ASLEEP, CPU_ASLEEP);
        for (unsigned i = 1; i < CPU_MAX; ++i)
            if ((asleep & ~restarted & (1u << i)) &&
                gta7lite_cpu_on(cpu_records[i].mpidr, (uintptr_t)arm_secondary_entry))
                restarted |= 1u << i;
#endif
    }
}
#endif

static bool sleep_asked(const struct cpu_record *cpu) {
#ifdef SOS2_CPU_SLEEP
    return load(&sleep_request) && (sleepers & (1u << cpu->index));
#else
    (void)cpu;
    return false;
#endif
}

/* A CPU with no thread to run waits for cpu_nudge, or a request to sleep. A
 * nudge sent while it slept is still there afterwards. It waits in WFE for
 * publish's event for about 50 us, then in WFI for its wake-up interrupt:
 * WFE does not wait under QEMU (HVF ignores it, TCG only yields), so there
 * the first 50 us are a poll, as on x64. One without that interrupt
 * (timer_wake_ready: its check failed, or a Redmi 2's) stays in WFE. */
static void rest(struct cpu_record *cpu) {
    bool interrupt = timer_wake_ready();
    uint64_t poll_until = time_us() + 50;
    while (!load(&cpu->nudged)) {
#ifdef SOS2_CPU_SLEEP
        if (sleep_asked(cpu)) {
            publish(&cpu->state, CPU_ASLEEP);
            cpu_sleep(cpu);
            continue;
        }
#endif
        if (!interrupt || time_us() < poll_until) {
            __asm__ volatile("wfe" ::: "memory");
            continue;
        }
        __atomic_store_n(&waiting[cpu->index], 1, __ATOMIC_RELAXED);
        __asm__ volatile("dmb ish" ::: "memory");
        if (!load(&cpu->nudged) && !sleep_asked(cpu)) __asm__ volatile("dsb sy\n wfi" ::: "memory");
        __atomic_store_n(&waiting[cpu->index], 0, __ATOMIC_RELAXED);
        timer_wake_clear();
    }
    __atomic_store_n(&cpu->nudged, 0, __ATOMIC_RELAXED);
    __asm__ volatile("dmb ish" ::: "memory");
}

_Noreturn void arm_cpu_secondary(struct cpu_record *cpu) {
    /* Also the warm entry after a standby power-down. A failed restart then
     * leaves the CPU asleep, out of service, rather than failing the system. */
    uint32_t failed = cpu->mmu_enabled ? CPU_ASLEEP : CPU_FAILED;
#ifdef SOS2_CPU_SLEEP
    if (cpu->mmu_enabled) {
        publish(&cpu->state, CPU_STARTING);
#ifdef SOS2_BOARD_REDMI2
        redmi2_cpu_power_resumed(cpu->index);
#endif
    }
#endif
    if (!vm_secondary_init()) {
        publish(&cpu->state, failed);
        goto park;
    }
    cpu->mmu_enabled = true;
    if (!timer_secondary_init()) {
        publish(&cpu->state, failed);
        goto park;
    }
    /* TLBs, caches and branch history start empty after power-up. */
    last_space[cpu->index] = 0;
    user_runtime_init();
    publish(&cpu->state, CPU_IDLE);
    publish(&cpu->serving, 1);
    for (;;) {
        if (process_slice_begin(cpu->index, CPU_SLICE(cpu))) run(cpu, true);
        rest(cpu);
    }
park:
    for (;;) __asm__ volatile("wfe");
}

void smp_init(const struct platform_devices *devices) {
    uint32_t boot = arch_cpu_affinity();
    cpu_records[0] =
        (struct cpu_record){.index = 0, .mpidr = boot, .state = CPU_IDLE, .mmu_enabled = true};
#ifdef __aarch64__
    cpu_records[0].exception_sp = EXCEPTION_SP(0);
#endif
    for (unsigned i = 0; i < CPU_MAX; ++i) arm_cpu_boot[i].mpidr = UINT32_MAX;
    unsigned next = 1;
    unsigned count = devices->psci_method && devices->psci_cpu_on ? devices->cpu_count : 0;
#ifdef native_prepare
    bool native = !count;
    if (native) count = native_prepare(boot);
#endif
    for (unsigned i = 0; i < count && next < CPU_MAX; ++i) {
        uint32_t id = devices->cpu_mpidr[i];
#ifdef native_prepare
        if (native) id = i;
#endif
        if (id == boot) continue;
        struct cpu_record *cpu = &cpu_records[next];
        *cpu = (struct cpu_record){.index = next, .mpidr = id, .state = CPU_STARTING};
#ifdef __aarch64__
        cpu->exception_sp = EXCEPTION_SP(next);
#endif
        uintptr_t stack = (uintptr_t)cpu_stacks[next - 1];
        arm_cpu_boot[next] = CPU_BOOT_RECORD(id, cpu, stack);
        spinlocks_enable();
        barrier();
        int32_t result;
#ifdef native_prepare
        if (native) result = native_release(id) ? 0 : -1;
        else
#endif
            result = arm_psci_call(devices->psci_method, devices->psci_cpu_on, id,
                                   (uintptr_t)arm_secondary_entry);
        if (!result) {
            uint64_t start = time_us();
            unsigned polls = 0;
            while (load(&cpu->state) == CPU_STARTING && time_us() - start < 1000000 &&
                   polls++ < 10000000) {
                /* Up to 1 s per CPU: the tablet's watchdog is fed meanwhile. */
                if (!(polls & 1023)) boot_progress_poll();
                __asm__ volatile("yield");
            }
            if (load(&cpu->state) == CPU_IDLE) online_mask |= 1u << next;
        }
        ++next; /* Late arrivals retain private stacks and are never reused. */
    }
#ifdef SOS2_BOARD_REDMI2
    if (native) {
        unsigned ready = redmi2_cpu_power_init(online_mask & redmi2_smp_warm_mask());
        sleepers = ready & ~1u;
        if (ready & 1) (void)redmi2_cpu0_power_init();
    }
#endif
#ifdef SOS2_BOARD_GTA7LITE
    if (devices->psci_method == CPU_BOOT_SMC) sleepers = online_mask & ~1u;
#endif
#ifdef SOS2_BOARD_NEXUS5
    if (native) sleepers = online_mask & ~1u;
#endif
}
