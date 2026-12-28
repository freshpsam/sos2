#include "port.h"
#include "utils/includes.h"
#include "utils/common.h"
#include "utils/eloop.h"
#include "platform.h"
#include "device.h"

enum { ARENA_SIZE = 512 * 1024, TIMER_COUNT = 16 };

static unsigned char arena[ARENA_SIZE] __attribute__((aligned(16)));

struct block {
    uint32_t size, used, reserved[2];
};

static struct timer {
    uint64_t when;
    eloop_timeout_handler callback;
    void *context, *user;
} timers[TIMER_COUNT];

static bool failed;

void mbedtls_platform_zeroize(void *p, size_t n) { wipe(p, n); }

void wifi_port_reset(void) {
    wipe(arena, sizeof(arena));
    memset(timers, 0, sizeof(timers));
    ((struct block *)arena)->size = sizeof(arena) - sizeof(struct block);
    failed = false;
}

bool wifi_port_failed(void) { return failed; }

void *wifi_os_malloc(size_t n) {
    if (!n) n = 1;
    if (n > ARENA_SIZE - 32) return 0;
    n = (n + 15) & ~(size_t)15;
    for (size_t at = 0; at < ARENA_SIZE;) {
        struct block *b = (void *)(arena + at);
        if (b->size > ARENA_SIZE - at - sizeof(*b)) {
            failed = true;
            return 0;
        }
        if (!b->used && b->size >= n) {
            if (b->size >= n + sizeof(*b) + 16) {
                struct block *next = (void *)(arena + at + sizeof(*b) + n);
                *next = (struct block){.size = b->size - n - sizeof(*b)};
                b->size = n;
            }
            b->used = 1;
            return b + 1;
        }
        at += sizeof(*b) + b->size;
    }
    return 0;
}

void *wifi_os_zalloc(size_t n) {
    void *p = wifi_os_malloc(n);
    if (p) memset(p, 0, n);
    return p;
}

void *os_memdup(const void *s, size_t n) {
    void *p = wifi_os_malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

int os_memcmp_const(const void *left, const void *right, size_t n) {
    const volatile unsigned char *a = left, *b = right;
    unsigned difference = 0;
    while (n--) difference |= *a++ ^ *b++;
    return difference;
}

void *wifi_crypto_calloc(size_t count, size_t n) {
    if (n && count > SIZE_MAX / n) return 0;
    return wifi_os_zalloc(count * n);
}

static struct block *find_block(void *p) {
    for (size_t at = 0; at < ARENA_SIZE;) {
        struct block *b = (void *)(arena + at);
        if (b->size > ARENA_SIZE - at - sizeof(*b)) break;
        if ((void *)(b + 1) == p && b->used) return b;
        at += sizeof(*b) + b->size;
    }
    failed = true;
    return 0;
}

void wifi_os_free(void *p) {
    if (!p) return;
    struct block *b = find_block(p);
    if (!b) return;
    wipe(b + 1, b->size);
    b->used = 0;
    for (size_t at = 0; at < ARENA_SIZE;) {
        b = (void *)(arena + at);
        size_t next = at + sizeof(*b) + b->size;
        if (next < ARENA_SIZE && !b->used && !((struct block *)(arena + next))->used) {
            b->size += sizeof(*b) + ((struct block *)(arena + next))->size;
            continue;
        }
        at = next;
    }
}

void *wifi_os_realloc(void *p, size_t n) {
    if (!p) return wifi_os_malloc(n);
    if (!n) {
        wifi_os_free(p);
        return 0;
    }
    struct block *b = find_block(p);
    if (!b) return 0;
    void *q = wifi_os_malloc(n);
    if (!q) return 0;
    memcpy(q, p, n < b->size ? n : b->size);
    wifi_os_free(p);
    return q;
}

int wifi_crypto_random(void *, unsigned char *p, size_t n) {
    if (wifi_device_secret_random(p, n)) {
        wipe(p, n);
        failed = true;
        return -1;
    }
    return 0;
}

int os_get_random(unsigned char *p, size_t n) { return wifi_crypto_random(0, p, n); }

int eloop_register_timeout(unsigned secs, unsigned usecs, eloop_timeout_handler cb, void *context,
                           void *user) {
    for (unsigned i = 0; i < TIMER_COUNT; ++i)
        if (!timers[i].callback) {
            timers[i] = (struct timer){time_us() + (uint64_t)secs * 1000000 + usecs, cb, context,
                                       user};
            return 0;
        }
    failed = true;
    return -1;
}

int eloop_cancel_timeout(eloop_timeout_handler cb, void *context, void *user) {
    int count = 0;
    for (unsigned i = 0; i < TIMER_COUNT; ++i)
        if (timers[i].callback == cb &&
            (context == ELOOP_ALL_CTX || timers[i].context == context) &&
            (user == ELOOP_ALL_CTX || timers[i].user == user)) {
            timers[i] = (struct timer){0};
            ++count;
        }
    return count;
}

void wifi_port_tick(uint64_t now) {
    /* A callback can rearm itself; each slot runs at most once per poll. */
    for (unsigned i = 0; i < TIMER_COUNT; ++i)
        if (timers[i].callback && timers[i].when <= now) {
            struct timer t = timers[i];
            timers[i] = (struct timer){0};
            t.callback(t.context, t.user);
        }
}
