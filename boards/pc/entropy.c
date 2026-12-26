#include "system/entropy.h"
#include "platform.h"

/* Secure randomness on a PC: the CPU's own generator, RDSEED's conditioned
 * entropy (RDRAND's output where it has no RDSEED, or runs dry), with the TSC
 * mixed in. Without RDRAND or RDSEED there is no randomness: no timer fallback.
 * https://www.intel.com/content/www/us/en/developer/articles/guide/intel-digital-random-number-generator-drng-software-implementation-guide.html
 */
enum { RETRIES = 64 };

static bool rdseed, rdrand;
static const char failed[] = "CPU random number generator failed";

static bool rdseed_word(uintptr_t *value) {
    unsigned char ok;
    __asm__ volatile("rdseed %0\n\tsetc %1" : "=r"(*value), "=qm"(ok)::"cc");
    return ok;
}

static bool rdrand_word(uintptr_t *value) {
    unsigned char ok;
    __asm__ volatile("rdrand %0\n\tsetc %1" : "=r"(*value), "=qm"(ok)::"cc");
    return ok;
}

/* A register's width from the CPU, retried a bounded number of times. */
static bool hardware(uintptr_t *value) {
    for (unsigned i = 0; rdseed && i < RETRIES; ++i) {
        if (rdseed_word(value)) return true;
        __asm__ volatile("pause");
    }
    for (unsigned i = 0; rdrand && i < RETRIES; ++i)
        if (rdrand_word(value)) return true;
    return false;
}

static const char *collect(uint8_t *seed, size_t size) {
    uintptr_t word;
    for (size_t at = 0; at < size; at += sizeof(word)) {
        if (!hardware(&word)) return failed;
        word ^= (uintptr_t)x86_rdtsc();
        memcpy(seed + at, &word, sizeof(word));
    }
    return 0;
}

static const char *start(const struct platform_devices *) {
    uint32_t leaves[4], basic[4] = {0}, extended[4] = {0};
    x86_cpuid(0, 0, leaves);
    if (leaves[0] >= 1) x86_cpuid(1, 0, basic);
    if (leaves[0] >= 7) x86_cpuid(7, 0, extended);
    rdrand = basic[2] >> 30 & 1;
    rdseed = extended[1] >> 18 & 1;
    if (!rdrand && !rdseed) return "CPU has no random number generator";
    /* A generator stuck on one value (as some firmware leaves AMD's after
     * resume) gives no randomness. */
    uintptr_t first, next;
    if (!hardware(&first)) return failed;
    for (unsigned i = 0; i < 8; ++i)
        if (hardware(&next) && next != first) return 0;
    return failed;
}

const struct entropy_source entropy_source = {.start = start, .collect = collect};
