#include "entropy.h"
#include "platform.h"
#include "sha256.h"

/* An HMAC_DRBG with SHA-256 (NIST SP 800-90A 10.1.2), which serves every
 * request in microseconds, seeded with 48 bytes from the board's source. It is
 * seeded again every 10 minutes or 1 MiB that it was used, by the service
 * worker and without holding up requests. There is no fallback: without its
 * source, or once that fails, there is no randomness until restart. */
enum { SEED = 48, RESEED_BYTES = 1 << 20, RESEED_US = 600000000 };

static uint8_t key[32] CPU_PRIVATE;
static uint8_t value[32] CPU_PRIVATE;
static uint64_t seeded_at, output;
static bool seeded, collecting;
static const char *failure = "Not initialized";

/* HMAC-SHA256 of the value with one optional byte and data appended. */
static void hmac(const uint8_t *separator, const void *data, size_t size, uint8_t out[32]) {
    uint8_t pad[64], inner[32];
    struct sha256 hash;
    for (unsigned i = 0; i < 64; ++i) pad[i] = (uint8_t)((i < 32 ? key[i] : 0) ^ 0x36);
    sha256_begin(&hash);
    sha256_add(&hash, pad, sizeof(pad));
    sha256_add(&hash, value, sizeof(value));
    if (separator) sha256_add(&hash, separator, 1);
    if (size) sha256_add(&hash, data, size);
    sha256_end(&hash, inner);
    for (unsigned i = 0; i < 64; ++i) pad[i] ^= 0x36 ^ 0x5c;
    sha256_begin(&hash);
    sha256_add(&hash, pad, sizeof(pad));
    sha256_add(&hash, inner, sizeof(inner));
    sha256_end(&hash, out);
    wipe(pad, sizeof(pad));
    wipe(inner, sizeof(inner));
    wipe(&hash, sizeof(hash));
}

/* HMAC_DRBG_Update (10.1.2.2). */
static void update(const void *data, size_t size) {
    static const uint8_t zero = 0, one = 1;
    hmac(&zero, data, size, key);
    hmac(0, 0, 0, value);
    if (!size) return;
    hmac(&one, data, size, key);
    hmac(0, 0, 0, value);
}

void entropy_service(void) {
    uint8_t seed[SEED];
    collecting = true;
    failure = entropy_source.collect(seed, SEED);
    collecting = false;
    /* Instantiate (10.1.2.3): key all zero, value all one. */
    if (!seeded) memset(value, 1, sizeof(value));
    seeded = !failure;
    if (seeded) update(seed, SEED);
    else {
        wipe(key, sizeof(key));
        wipe(value, sizeof(value));
    }
    wipe(seed, SEED);
    seeded_at = time_us();
    output = 0;
}

void entropy_init(const struct platform_devices *devices) {
    failure = entropy_source.start(devices);
    if (!failure && !entropy_source.slow) entropy_service();
}

bool entropy_available(void) { return !failure; }

const char *entropy_error(void) { return failure; }

bool entropy_pending(void) {
    return output && !collecting &&
           (output >= RESEED_BYTES || loop_time_us() - seeded_at >= RESEED_US);
}

bool entropy_seed(void) {
    if (!failure && !seeded && !collecting) entropy_service();
    return seeded;
}

size_t entropy_read_now(void *out, size_t size) {
    if (!seeded || size > 256) return 0;
    for (size_t at = 0; at < size; at += 32) {
        hmac(0, 0, 0, value);
        memcpy((uint8_t *)out + at, value, size - at < 32 ? size - at : 32);
    }
    update(0, 0);
    output += size;
    return size;
}

size_t entropy_read(void *out, size_t size) {
    return entropy_seed() ? entropy_read_now(out, size) : 0;
}
