#include "gic.h"
#include "platform.h"
#ifdef SOS2_BOARD_REDMI2
#include "redmi2/redmi2.h"
#endif
#include "smp.h"

/* The architectural virtual timer, whose interrupt ends a slice on every CPU
 * (gic.h has the interrupt controller). A bounded live check that it reaches
 * the CPU must pass before any user IRQ is unmasked. CPU 0 can also use the
 * timer to idle between polls with IRQs masked. */
static bool ready;
static uint32_t hz;
static unsigned interrupt;
/* The interrupt that wakes an idle secondary CPU from WFI (cpu_rest), which
 * cpu_nudge sends: SGI 1, as SGI 0 is the Qualcomm boards' cold-boot and
 * standby wake-up. Each secondary sets it up for itself once its timer's
 * route passes (wake_route): its address, 0 for none. The Redmi 2's have
 * none, so they wait in WFE: their power controllers are armed for standby
 * from boot (boards/redmi2/cpu_power.c), and each WFI ran that sequence,
 * from which cores woke late or not at all, holding up their threads. */
#ifdef SOS2_BOARD_REDMI2
enum { WAKE_ROUTED = 0 };
#else
enum { WAKE_ROUTED = 1 };
#endif
static uint64_t wake_routes[CPU_MAX];

static void stop(void) {
    arch_timer_set_control(0);
    barrier();
    gic_timer_clear();
    barrier();
}

static uint64_t ticks(uint32_t us) { return ((uint64_t)hz * us + 999999) / 1000000; }

/* The looks are counted too, for a counter that stands still. */
bool timer_offered(uint32_t id, uint64_t start) {
    uint64_t limit = ticks(20000);
    for (unsigned n = 0; n < 200000; ++n) {
        if ((id != interrupt || (arch_timer_control() & 4)) && gic_offered() == id) return true;
        if (arch_counter_synchronized() - start > limit) break;
    }
    return false;
}

const char *timer_routed(uint64_t compare) {
    uint64_t start = arch_counter_synchronized();
    arch_timer_set_compare(start + ticks(1000));
    arch_timer_set_control(1);
    barrier();
    bool routed = timer_offered(interrupt, start);
    stop();
    arch_timer_set_compare(compare);
    return routed ? gic_timer_gone() : "virtual timer did not reach CPU interrupt interface";
}

const char *timer_init(const struct timer_route *route) {
    interrupt = route->interrupt;
    if (!arch_kernel_masked()) return "requires SVC or EL1 with IRQ/FIQ masked";
    hz = arch_counter_frequency();
    if (hz < 1000 || hz > 1000000000) return "invalid timer frequency";
    const char *error = gic_identify(route);
    if (!error && (arch_timer_control() & 1)) error = "virtual timer already owned";
    if (!error) error = gic_cpu_init(true);
    ready = !error;
    return error;
}

/* A secondary's wake-up. One sent to itself must reach its CPU interface and
 * clear again, as the timer's interrupt did: else the CPU waits with WFE
 * (timer_wake_ready). */
static uint64_t wake_route(void) {
    uint64_t route = gic_wake_init();
    if (!route) return 0;
    bool seen = timer_offered(WAKE_SGI, arch_counter_synchronized());
    gic_wake_clear();
    barrier();
    return seen && timer_offered(GIC_NONE, arch_counter_synchronized()) ? route : 0;
}

bool timer_wake_ready(void) { return wake_routes[arch_cpu_local()->index] != 0; }

void timer_wake(unsigned cpu) { gic_wake(wake_routes[cpu]); }

void timer_wake_clear(void) { gic_wake_clear(); }

bool timer_secondary_init(void) {
    if (!ready || arch_counter_frequency() != hz || !arch_kernel_masked() ||
        (arch_timer_control() & 1) || gic_cpu_init(false))
        return false;
    wake_routes[arch_cpu_local()->index] = WAKE_ROUTED ? wake_route() : 0;
    return true;
}

void timer_arm_us(uint32_t microseconds) {
    if (!ready) panic("scheduler timer not initialized");
    if (!microseconds || microseconds > 5000) microseconds = 5000;
    arch_timer_set_control(0);
    arch_timer_set_compare(arch_counter_synchronized() + ticks(microseconds));
    arch_timer_set_control(1);
}

static _Noreturn void unexpected(uint32_t id) {
    struct cpu_record *cpu = arch_cpu_local();
    unsigned index = cpu && cpu->index < CPU_MAX ? cpu->index : 0;
    static char texts[CPU_MAX][48];
    char *text = texts[index];
    decimal(stpcpy(text, "unexpected scheduler interrupt "), id & 0x1fff);
    panic(text);
}

/* IDs 1020-1023 acknowledge nothing (1023: spurious, the interrupt gone by
 * the time it was read, which the Nexus 5's cores see a few times in 10 s
 * under load; 1022: one this world may not take). They are not ended, and
 * the trap is a preemption point like the timer's. So is a wake-up SGI that
 * came after its CPU had left WFI, which is ended. Any other interrupt than
 * the scheduler's is a fault: its ID on the panic screen. */
void timer_stop(bool acknowledge) {
    if (acknowledge) {
        uint32_t acknowledged = gic_acknowledge(), id = acknowledged & 1023;
        arch_timer_set_control(0);
        barrier();
        if (id < 1020) {
            if (id != interrupt && id != WAKE_SGI) unexpected(acknowledged);
            gic_end(acknowledged);
        }
    }
    stop();
}

/* Timed idle with IRQs masked: sleep until about `microseconds` (at most
 * 1 s) have passed; an early wake only means an earlier poll. QEMU halts the
 * CPU in WFI until the virtual timer's interrupt is pending; it is never taken.
 * On the phone CPU 0 powers down until a memory-mapped timer wakes it
 * (boards/redmi2/cpu_power.c). Where that is not ready it waits in WFE, woken
 * by the virtual counter's event stream (bit 15 rising: 3.4 ms at 19.2 MHz):
 * WFI could start a power-collapse sequence that an inherited SPM
 * configuration may arm.
 * https://developer.arm.com/documentation/ddi0406/c (B8.1.5 event streams) */
void cpu_sleep_us(uint32_t microseconds) {
    if (!ready || !microseconds) return;
    if (microseconds > 1000000) microseconds = 1000000;
    uint64_t deadline = arch_counter_synchronized() + ticks(microseconds);
#ifdef SOS2_BOARD_REDMI2
    /* Short desktop waits keep the core powered. Use coarse counter events
     * until close to the deadline, then bit 9 (53 us at 19.2 MHz). */
    bool short_wait = microseconds <= 8000;
    if (!short_wait && redmi2_cpu0_sleep(microseconds)) return;
    uint32_t saved_kctl = arch_timer_kernel_control(), control = saved_kctl;
    /* The power key's line rising ends the wait, as it ends a power-down;
     * one already up is left to the caller's polls. */
    bool watch = !short_wait && !redmi2_cpu0_source_raised();
    for (;;) {
        uint64_t now = arch_counter_synchronized();
        if ((int64_t)(now - deadline) >= 0 || (watch && redmi2_cpu0_source_raised())) break;
        /* Bit n rises once per 2^(n+1) ticks. Only choose a coarser bit
         * when at least one full period still fits in the desktop wait. */
        unsigned bit = 15;
        if (short_wait && deadline - now < (1u << 16))
            bit = deadline - now >= (1u << 13) ? 12 : 9;
        uint32_t stream = (saved_kctl & ~0xfcu) | (bit << 4) | (1u << 2);
        if (stream != control) {
            arch_timer_set_kernel_control(stream);
            control = stream;
        }
        __asm__ volatile("wfe" ::: "memory");
    }
    arch_timer_set_kernel_control(saved_kctl);
#else
    arch_timer_set_control(0);
    arch_timer_set_compare(deadline);
    arch_timer_set_control(1);
    barrier();
    __asm__ volatile("dsb sy\n wfi" ::: "memory");
    stop();
#endif
}
