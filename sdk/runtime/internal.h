#ifndef SOS2_RUNTIME_INTERNAL_H
#define SOS2_RUNTIME_INTERNAL_H
#include <sos2/features.h>
#include <sos2.h>
#include <sos2/system.h>
#include <stdint.h>
#include <stddef.h>
#include <time.h>
#include <sys/reent.h>
#include <pthread.h>
#include "syscall.h"
#define SOS2_KEYS 64
/* Keep malloc's growing break separate from mmap, stacks and TLS. These are
 * virtual address limits; all allocations still share the process quota. The
 * engine maps everything (programs/browser/web_malloc.c), so mmap's range
 * spans the quota: 2 GiB of the heap window on 64-bit systems, 768 MiB on x86
 * and 544 MiB on ARM32, which leaves programs' malloc a 48 MiB break. */
#ifdef __LP64__
#define SOS2_BRK_BASE 0x10c0000000ul
#elif defined(__i386__)
#define SOS2_BRK_BASE 0xbc000000u
#else
#define SOS2_BRK_BASE 0x3c000000u
#endif

static inline sos2_status sos2_map(unsigned pages, unsigned permissions) {
    return call4(SYS_MEMORY_MAP, USER_HEAP_BASE, SOS2_BRK_BASE, pages, permissions);
}

struct sos2_thread {
    uint32_t used, tid, completion, detached, joining;
    void *(*entry)(void *);
    void *argument, *result;
    void *mapping, *tls, *stack;
    unsigned pages, tls_pages, stack_size;
    struct _reent reent;
    const void *keys[SOS2_KEYS];
    uint32_t key_generations[SOS2_KEYS];
};

struct sos2_lock {
    uint32_t owner, depth, waiters;
};
/* The kernel's start block (start.c): sos2_start() without the call. */
extern const struct user_start *sos2_start_block;
struct sos2_thread *sos2_self(void);
void sos2_threads_init(void);
void sos2_lock(struct sos2_lock *);
int sos2_trylock(struct sos2_lock *);
void sos2_unlock(struct sos2_lock *);
int sos2_result(int);
uint64_t sos2_clock(int);
int sos2_clock_read(int, uint64_t *);

static inline sos2_word sos2_ptr(const void *p) { return (sos2_word)(uintptr_t)p; }

static inline uint32_t sos2_load(const uint32_t *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }

static inline void sos2_store(uint32_t *p, uint32_t v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }

static inline int sos2_cas(uint32_t *p, uint32_t expected, uint32_t value) {
    return __atomic_compare_exchange_n(p, &expected, value, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

/* A checked timespec (no negative part, nanoseconds below a second) in
 * microseconds, rounded up; a far one ("forever") saturates, not wraps. */
static inline uint64_t sos2_timespec_us(const struct timespec *t) {
    if ((uint64_t)t->tv_sec >= UINT64_MAX / 1000000 - 1) return UINT64_MAX;
    return (uint64_t)t->tv_sec * 1000000 + ((uint64_t)t->tv_nsec + 999) / 1000;
}
#endif
