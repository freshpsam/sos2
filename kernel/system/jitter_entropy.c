#include "entropy.h"
#include "platform.h"
#include "process/kernel_io.h"
#include "jitterentropy.h"
#include <setjmp.h>
#ifdef SOS2_BOARD_GTA7LITE
#include "gta7lite/gta7lite.h"
#endif

/* Secure randomness on the Redmi 2, the Nexus 5 and the Galaxy Tab A7 Lite,
 * which have no virtio RNG: jitterentropy's CPU timing jitter, measured with
 * the generic timer's count (the Nexus 5's with the CPU's cycle counter,
 * below). A collection of 32 bytes is about 155 million instructions of the
 * library, which is compiled without optimization, and a quarter of a
 * million accesses to its uncached noise memory: tenths of a second to
 * seconds, by the CPU's clock (read_once).
 * Private, supervisor-only memory, including all temporary self-test state.
 * No user mapping, device PRNG credit, deterministic seed or timer fallback.
 * Every collector passes the library's startup tests: startup runs up to
 * three times when the library gives its collector up, and a collection
 * that fails an intermittent health test gets a new collector, three times
 * a boot. Other failures, timeouts included, turn randomness off until
 * restart. */
enum {
    UNIT = 4096,
    STATE_UNITS = 16,
    NOISE_UNITS = 1024,
    NOISE_MIN = 64 * 1024,
    CHUNK = 32,
    STARTS = 3,
    RECOVERIES = 3
};

/* Two arenas. jitterentropy times accesses to its noise memory (1 MiB, and
 * the only allocation of 64 KiB or more), which upstream sizes past the
 * caches so that they reach the DRAM. Uncached kernel BSS makes sure of it
 * whatever the caches hold: cached, the Nexus 5's 2 MiB L2 kept all of it,
 * and the collector's startup health tests failed on some boots. The
 * collectors' other state stays cached. The noise arena holds two: after a
 * health test fails during startup, the collector is replaced by one with
 * twice the noise memory before the first is freed. If that one fails too,
 * its own replacement (4 MiB) does not fit: the library gives up and frees
 * everything, and start() begins again in empty arenas. A collector that
 * fails a collection is freed before its replacement starts. */
static unsigned char noise_memory[UNIT * NOISE_UNITS] __attribute__((aligned(4096)));
static unsigned char state_memory[UNIT * STATE_UNITS]
    __attribute__((aligned(4096))) CPU_PRIVATE;
static unsigned short noise_allocated[NOISE_UNITS], state_allocated[STATE_UNITS];

static const struct arena {
    unsigned char *memory;
    unsigned short *allocated;
    unsigned units;
} arenas[] = {{state_memory, state_allocated, STATE_UNITS},
              {noise_memory, noise_allocated, NOISE_UNITS}};
static struct rand_data *collector;
static jmp_buf escape;
static uint64_t started, budget;
static uint32_t hz, samples;
static unsigned recoveries;
static bool active;
static const char *failure;

enum entropy_phase { STARTUP, COLLECTOR, READ };
static enum entropy_phase phase;

#ifdef SOS2_BOARD_NEXUS5
/* The Nexus 5's samples are the CPU's cycles (PMCCNTR, 32 bits, extended
 * here). Its generic timer ticks every 78th cycle of the same crystal at the
 * startup clock, which gave the collector's SHA-3 startup phase (about
 * 216,000 cycles each time) two to five distinct deltas: its lag test failed
 * on some boots (2026-12-05). Deadlines stay on the generic timer. A guarded
 * operation runs on one CPU and turns that CPU's counter on first; one that
 * does not count at startup leaves the generic timer's ticks. */
static bool cycles;

static void cycles_start(void) {
    uint32_t control;
    __asm__ volatile("mrc p15, 0, %0, c9, c12, 0" : "=r"(control));
    /* PMCR: the counters on (E), counting every cycle (D clear); PMCNTENSET:
     * the cycle counter. */
    control = (control | 1u) & ~8u;
    __asm__ volatile("mcr p15, 0, %0, c9, c12, 0\n mcr p15, 0, %1, c9, c12, 1\n isb"
                     :
                     : "r"(control), "r"(1u << 31)
                     : "memory");
}

static uint32_t cycles_read(void) {
    uint32_t value;
    __asm__ volatile("isb\n mrc p15, 0, %0, c9, c13, 0" : "=r"(value));
    return value;
}

static void sample_source(void) {
    cycles_start();
    uint32_t first = cycles_read();
    delay_us(10);
    cycles = cycles_read() - first >= 1000; /* 10 us at 100 MHz */
}

static void sample_prepare(void) {
    if (cycles) cycles_start();
}

static uint64_t sample(uint64_t ticks) {
    static uint32_t last;
    static uint64_t wraps;
    if (!cycles) return ticks;
    uint32_t now = cycles_read();
    if (now < last) wraps += 1ull << 32;
    last = now;
    return wraps | now;
}
#else
static void sample_source(void) {}

static void sample_prepare(void) {}

static uint64_t sample(uint64_t ticks) { return ticks; }
#endif

void jent_memset_secure(void *p, size_t n) { wipe(p, n); }

void *jent_zalloc(size_t size) {
    const struct arena *a = &arenas[size >= NOISE_MIN];
    if (!size || size > a->units * UNIT) return 0;
    unsigned count = (size + UNIT - 1) / UNIT, run = 0;
    for (unsigned i = 0; i < a->units; ++i) {
        run = a->allocated[i] ? 0 : run + 1;
        if (run == count) {
            unsigned first = i + 1 - count;
            for (unsigned j = first; j <= i; ++j) a->allocated[j] = (unsigned short)(i + 1 - j);
            memset(a->memory + first * UNIT, 0, count * UNIT);
            return a->memory + first * UNIT;
        }
    }
    return 0;
}

void jent_zfree(void *p, size_t) {
    if (!p) return;
    uintptr_t address = (uintptr_t)p;
    const struct arena *a = 0;
    for (unsigned i = 0; i < sizeof(arenas) / sizeof(arenas[0]); ++i)
        if (address >= (uintptr_t)arenas[i].memory &&
            address < (uintptr_t)arenas[i].memory + arenas[i].units * UNIT)
            a = &arenas[i];
    if (!a || (address - (uintptr_t)a->memory) % UNIT) panic("entropy allocation invalid");
    unsigned first = (address - (uintptr_t)a->memory) / UNIT, count = a->allocated[first];
    if (!count || count > a->units - first) panic("entropy allocation corrupt");
    wipe(p, count * UNIT);
    for (unsigned i = 0; i < count; ++i) a->allocated[first + i] = 0;
}

void jent_get_nstime(uint64_t *out) {
    uint64_t now = arch_counter_synchronized();
    /* A sample cap also terminates a stuck architectural counter. An escape
     * is final: it leaves the library halfway through a call, so nothing is
     * tried again, and disable() wipes all the allocations. */
    if (!active) panic("entropy sampling outside guarded call");
#ifdef SOS2_BOARD_GTA7LITE
    /* LK's watchdog keeps running through the startup tests, which may take
     * seconds. */
    if (!(samples % 1024)) gta7lite_watchdog_feed();
#endif
    if (++samples > 1000000) failure = "Timing sample limit reached";
    else if (now < started) failure = "Timing counter moved backwards";
    else if (now - started >= budget)
        failure = phase == STARTUP     ? "Startup test timed out"
                  : phase == COLLECTOR ? "Collector startup timed out"
                                       : "Random collection timed out";
    else {
        *out = sample(now);
        return;
    } /* Raw ticks preserve every bit of counter resolution. */
    longjmp(escape, 1);
}

static void disable(void) {
    active = false;
    collector = 0;
    for (unsigned i = 0; i < sizeof(arenas) / sizeof(arenas[0]); ++i) {
        wipe(arenas[i].memory, arenas[i].units * UNIT);
        memset(arenas[i].allocated, 0, arenas[i].units * sizeof(arenas[i].allocated[0]));
    }
}

static const char *startup_error(int code) {
    switch (code) {
        case ENOTIME: return "Timing counter unavailable";
        case ECOARSETIME: return "Timing counter too coarse";
        case ENOMONOTONIC: return "Timing counter not monotonic";
        case EMINVARIATION: return "Insufficient timing variation";
        case EVARVAR:
        case EMINVARVAR: return "Insufficient timing jitter";
        case EPROGERR: return "Startup configuration rejected";
        case ESTUCK: return "Startup timing samples stuck";
        case EHEALTH: return "Startup health test failed";
        case ERCT: return "Startup repetition test failed";
        case EHASH: return "Hash self-test failed";
        case EMEM: return "Startup memory unavailable";
        case EGCD: return "Timing divisor test failed";
        default: return "Unknown startup test failure";
    }
}

/* Each guarded library operation gets its own deadline. A successful
 * startup test must not consume the collector's entire time allowance. */
static void guard(enum entropy_phase next, uint64_t ticks) {
    sample_prepare();
    phase = next;
    started = arch_counter_synchronized();
    budget = ticks;
    samples = 0;
    active = true;
}

/* One startup: the library's startup test, then a collector through its
 * startup health tests. 1 with the collector; 0 when the library gave it up,
 * having freed all it took; -1 for any other failure. */
static int start_once(void) {
    guard(STARTUP, (uint64_t)hz * 10);
    if (setjmp(escape)) return -1;
    /* 1 MiB initial noise memory, allowed to grow inside its 4 MiB arena.
     * Upstream enforces its minimum oversampling rate even when zero is used. */
    unsigned flags = JENT_DISABLE_INTERNAL_TIMER | JENT_FORCE_FIPS | JENT_MAX_MEMSIZE_1MB;
    int error = jent_entropy_init_ex(0, flags);
    if (error) {
        failure = startup_error(error);
        return -1;
    }
    guard(COLLECTOR, (uint64_t)hz * 10);
    if (!(collector = jent_entropy_collector_alloc(0, flags))) {
        failure = "Collector startup failed";
        return 0;
    }
    return 1;
}

/* A timer coarse for the CPU can make the SHA-3 startup phase too regular
 * for the lag test in a collector and its replacement alike (the Nexus 5's
 * generic timer did on 2 of 3 boots on 2026-12-05), so startup gets three
 * attempts, each held to the same tests. */
static bool start(void) {
    int result = 0;
    for (unsigned i = 0; i < STARTS && !result; ++i) result = start_once();
    if (result < 1) {
        disable();
        return false;
    }
    failure = 0;
    return true;
}

static const char *start_source(const struct platform_devices *) {
    hz = arch_counter_frequency();
    if (!hz) return "Timing frequency unavailable";
    sample_source();
    if (start()) active = false;
    return failure;
}

/* The read's size, the library's error, or 0 after an escape. */
static ssize_t read_once(void *out, size_t size) {
#if defined(SOS2_BOARD_NEXUS5) || defined(SOS2_BOARD_REDMI2)
    /* The deadline is for standby's clock: the service worker seeds again
     * in standby too, and a collection may be running as standby begins.
     * The Nexus 5 collects slowly: 32 bytes took about 1.2 s at the 960 MHz
     * its bootloader leaves (2026-11-20), so about 4 s once standby parks
     * CPU 0 and the L2 at 300 MHz (boards/nexus5/cpu_clock.c). The Redmi 2's
     * read met 1 s at the 800 MHz and more it has awake, but is 155 million
     * instructions (its build's library, counted in QEMU on 2026-12-27):
     * 0.78 s at one a cycle at standby's 200 MHz (boards/redmi2/cpu_clock.c)
     * before the uncached accesses, which 1 s cannot be relied on to
     * cover, and a miss is final. */
    guard(READ, (uint64_t)hz * 8);
#else
    guard(READ, hz);
#endif
    if (setjmp(escape)) return 0;
    return jent_read_entropy(collector, out, size);
}

static bool collect(void *out, size_t size) {
    ssize_t result = read_once(out, size);
    /* An intermittent failure (RCT, APT, lag, RCT with memory) stays with
     * its collector, so a new one passes the startup tests and the read is
     * tried once more. Other results, the permanent failures among them,
     * and timeouts are final. */
    if ((result == -2 || result == -3 || result == -5 || result == -9) &&
        recoveries < RECOVERIES) {
        ++recoveries;
        jent_entropy_collector_free(collector);
        collector = 0;
        if (!start()) return false;
        result = read_once(out, size);
    }
    if (result != (ssize_t)size) {
        if (result) failure = "Continuous health test failed";
        disable();
        return false;
    }
    active = false;
    return true;
}

static const char *collect_seed(uint8_t *seed, size_t size) {
    for (size_t at = 0; at < size; at += CHUNK) {
        if (!collect(seed + at, size - at < CHUNK ? size - at : CHUNK)) return failure;
        /* Yield only between complete collections, never inside a timing
         * measurement. */
        kernel_io_wait();
    }
    return 0;
}

const struct entropy_source entropy_source = {
    .start = start_source, .collect = collect_seed, .slow = true};
