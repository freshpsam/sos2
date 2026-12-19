#include "entropy.h"
#include "platform.h"
#include "kernel_io.h"
#include "sha256.h"
#include "jitterentropy.h"
#include <setjmp.h>
#ifdef SOS2_BOARD_GTA7LITE
#include "gta7lite.h"
#endif

/* Secure randomness on the Redmi 2, the Nexus 5 and the Galaxy Tab A7 Lite,
 * which have no virtio RNG: jitterentropy's CPU timing jitter, measured with the generic
 * timer's count (the Nexus 5's with the CPU's cycle counter, below), seeds an
 * HMAC_DRBG with SHA-256 (NIST SP 800-90A), which
 * serves every request. A jitter collection takes tens of milliseconds per
 * 32 bytes, so the generator is seeded from 48 bytes of it on the first
 * request and reseeded the same way every 10 minutes or 1 MiB; requests in
 * between take microseconds and never wait for the service worker.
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
    SEED = 48,
    RESEED_BYTES = 1 << 20,
    RESEED_US = 600000000,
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
    __attribute__((aligned(4096), section(".cpu_private")));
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
static bool attempted, ready, active;
static const char *failure = "Not initialized";

enum entropy_phase { STARTUP, COLLECTOR, READ };
static enum entropy_phase phase;

/* The generator's key and value; seeded once a collection has filled them. */
static struct {
    uint8_t key[32], value[32];
    uint64_t seeded_at, output;
    bool seeded;
} drbg __attribute__((section(".cpu_private")));

bool entropy_available(void) { return ready; }

const char *entropy_error(void) { return failure; }

static uint32_t frequency(void) { return arch_counter_frequency(); }

static uint64_t counter(void) { return arch_counter_synchronized(); }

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

void jent_memset_secure(void *p, size_t n) {
    volatile unsigned char *s = p;
    while (n--) *s++ = 0;
}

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

void jent_zfree(void *p, size_t size) {
    (void)size;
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
    jent_memset_secure(p, count * UNIT);
    for (unsigned i = 0; i < count; ++i) a->allocated[first + i] = 0;
}

void jent_get_nstime(uint64_t *out) {
    uint64_t now = counter();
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
    active = ready = false;
    collector = 0;
    jent_memset_secure(&drbg, sizeof(drbg));
    for (unsigned i = 0; i < sizeof(arenas) / sizeof(arenas[0]); ++i) {
        jent_memset_secure(arenas[i].memory, arenas[i].units * UNIT);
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
    started = counter();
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

bool entropy_init(const struct platform_devices *devices) {
    (void)devices;
    if (attempted) return ready;
    attempted = true;
    hz = frequency();
    if (!hz) {
        failure = "Timing frequency unavailable";
        disable();
        return false;
    }
    sample_source();
    if (!start()) return false;
    active = false;
    ready = true;
    return true;
}

/* The read's size, the library's error, or 0 after an escape. */
static ssize_t read_once(void *out, size_t size) {
#ifdef SOS2_BOARD_NEXUS5
    /* The Nexus 5 collects slowly: 32 bytes took about 1.2 s at the 960 MHz
     * its bootloader leaves (2026-11-20), so about 4 s once standby parks
     * CPU 0 and the L2 at 300 MHz (boards/nexus5/cpu_clock.c), which a
     * collection already running then meets. */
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

/* HMAC-SHA256 of the value with one optional byte and data appended. */
static void hmac(const uint8_t key[32], const uint8_t *separator, const void *data, size_t size,
                 uint8_t out[32]) {
    uint8_t pad[64], inner[32];
    struct sha256 hash;
    for (unsigned i = 0; i < 64; ++i) pad[i] = (uint8_t)((i < 32 ? key[i] : 0) ^ 0x36);
    sha256_begin(&hash);
    sha256_add(&hash, pad, sizeof(pad));
    sha256_add(&hash, drbg.value, sizeof(drbg.value));
    if (separator) sha256_add(&hash, separator, 1);
    if (size) sha256_add(&hash, data, size);
    sha256_end(&hash, inner);
    for (unsigned i = 0; i < 64; ++i) pad[i] = (uint8_t)((i < 32 ? key[i] : 0) ^ 0x5c);
    sha256_begin(&hash);
    sha256_add(&hash, pad, sizeof(pad));
    sha256_add(&hash, inner, sizeof(inner));
    sha256_end(&hash, out);
    jent_memset_secure(pad, sizeof(pad));
    jent_memset_secure(inner, sizeof(inner));
    jent_memset_secure(&hash, sizeof(hash));
}

/* HMAC_DRBG_Update (SP 800-90A 10.1.2.2). */
static void update(const void *data, size_t size) {
    static const uint8_t zero = 0, one = 1;
    hmac(drbg.key, &zero, data, size, drbg.key);
    hmac(drbg.key, 0, 0, 0, drbg.value);
    if (!size) return;
    hmac(drbg.key, &one, data, size, drbg.key);
    hmac(drbg.key, 0, 0, 0, drbg.value);
}

static void generate(unsigned char *out, size_t size) {
    for (size_t at = 0; at < size; at += 32) {
        hmac(drbg.key, 0, 0, 0, drbg.value);
        size_t n = size - at < 32 ? size - at : 32;
        memcpy(out + at, drbg.value, n);
    }
    update(0, 0);
    drbg.output += size;
}

static bool seed_due(void) {
    return !drbg.seeded || drbg.output >= RESEED_BYTES || time_us() - drbg.seeded_at >= RESEED_US;
}

size_t entropy_read_now(void *out, size_t size) {
    if (!ready || !out || !size || size > 256 || seed_due()) return 0;
    generate(out, size);
    return size;
}

size_t entropy_read(void *out, size_t size) {
    if (!ready || !out || !size || size > 256 || active) return 0;
    if (seed_due()) {
        unsigned char seed[SEED];
        for (size_t i = 0; i < SEED; i += CHUNK) {
            size_t count = SEED - i < CHUNK ? SEED - i : CHUNK;
            if (!collect(seed + i, count)) {
                jent_memset_secure(seed, sizeof(seed));
                return 0;
            }
            /* Yield only between complete collections, never inside a
             * timing measurement. SYS_RANDOM_READ runs on the serialized
             * service worker. */
            kernel_io_wait();
        }
        if (!drbg.seeded) {
            /* Instantiate (10.1.2.3): key all zero, value all one. */
            memset(drbg.key, 0, sizeof(drbg.key));
            memset(drbg.value, 1, sizeof(drbg.value));
        }
        update(seed, sizeof(seed));
        jent_memset_secure(seed, sizeof(seed));
        drbg.seeded = true;
        drbg.seeded_at = time_us();
        drbg.output = 0;
    }
    generate(out, size);
    return size;
}
