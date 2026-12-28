#include "internal.h"
#include "library.h"
#include <errno.h>
#include <malloc.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/lock.h>

static struct sos2_thread threads[USER_THREAD_MAX];
static struct sos2_lock registry_lock;
/* One past the last of threads[] used since the start, under registry_lock:
 * scans stop there, so the table's untouched entries take no memory. */
static unsigned thread_end = 1;
/* Threads that have not left yet: the last one's pthread_exit is an exit. */
static uint32_t live_threads = 1;

static struct {
    unsigned used, generation;
    void (*destroy)(void *);
} keys[SOS2_KEYS];

extern char __tls_start[], __tls_data_end[], __tls_end[];

/* Variant 1 TLS, as both ARM ABIs specify: the thread pointer addresses the
 * TCB, two words, and the TLS block follows it at the block's alignment.
 * x64's and x86's are variant 2: the TLS block ends at the thread pointer
 * (the base of x64's FS, of x86's GS), aligned, and the TCB starts there.
 * The TCB's first word points to itself, as variant 2 has it, its second to
 * the thread's struct sos2_thread. The block's alignment is USER_TLS_ALIGN,
 * which program.ld checks. */
#if defined(__x86_64__) || defined(__i386__)
#define TLS_VARIANT_2 1
#endif

/* The GL library's USER_TLS_LIBRARY bytes next to the thread pointer
 * (library.h): an input section of their own, which program.ld places first
 * in the program's TLS on ARM and last on x64 and x86. Padding there in the
 * script alone is not enough: ld leaves it out of the TLS offsets when no
 * input section shares its output section. */
#ifdef TLS_VARIANT_2
#define LIBRARY_TLS_TYPE "@nobits"
#else
#define LIBRARY_TLS_TYPE "%progbits"
#endif
__asm__(".section .sos2.library_tls,\"awT\"," LIBRARY_TLS_TYPE
        "\n\t.p2align 4\n\t.space 256\n\t.previous");
_Static_assert(USER_TLS_LIBRARY == 256 && USER_TLS_ALIGN == 16, "the reserve above, and the TCB");

/* The TLS block's size, rounded to its alignment as ld rounds it. */
static inline size_t tls_size(void) {
    return ((size_t)(__tls_end - __tls_start) + USER_TLS_ALIGN - 1) & ~(size_t)(USER_TLS_ALIGN - 1);
}

/* Where the thread pointer is in a thread's TLS pages, and from there the
 * TLS block and the GL library's bytes. */
#ifdef TLS_VARIANT_2
#define TLS_POINTER tls_size()
#define TLS_BLOCK   -(ptrdiff_t)tls_size()
#define TLS_LIBRARY -(ptrdiff_t)USER_TLS_LIBRARY
#else
#define TLS_POINTER 0
#define TLS_BLOCK   USER_TLS_ALIGN
#define TLS_LIBRARY USER_TLS_ALIGN
#endif

static inline void *tls_pointer(const struct sos2_thread *t) {
    return (char *)t->tls + TLS_POINTER;
}

/* ELF general-dynamic TLS uses a module/offset pair even in static PIC
 * libraries. There is exactly one TLS module in a native SOS2 executable.
 * x86's GNU dialect passes the pair's address in eax. */
#ifdef __i386__
__attribute__((regparm(1))) void *___tls_get_addr(const sos2_word index[2]) {
#else
void *__tls_get_addr(const sos2_word index[2]) {
#endif
    if (index[0] != 1 || index[1] > (uintptr_t)(__tls_end - __tls_start)) abort();
    return (char *)__builtin_thread_pointer() + TLS_BLOCK + index[1];
}

static inline struct sos2_thread *self_thread(void) {
    return ((struct sos2_thread **)__builtin_thread_pointer())[1];
}

/* A thread's own id is its completion word, which the kernel set before the
 * thread ran and clears only once it is gone: a plain load, and no call.
 * Inline below: every lock and key lookup asks, 1.5% of YouTube's main
 * thread on the Nexus 5 as calls. */
static inline unsigned self_id(void) {
    return __atomic_load_n(&self_thread()->completion, __ATOMIC_RELAXED);
}

struct _reent *__getreent(void) { return &self_thread()->reent; }

static int trylock(struct sos2_lock *lock) {
    unsigned self = self_id();
    if (sos2_load(&lock->owner) == self) {
        ++lock->depth;
        return 1;
    }
    if (!sos2_cas(&lock->owner, 0, self)) return 0;
    lock->depth = 1;
    return 1;
}

void sos2_lock(struct sos2_lock *lock) {
    if (trylock(lock)) return;
    __atomic_add_fetch(&lock->waiters, 1, __ATOMIC_ACQ_REL);
    /* Pairs with sos2_unlock's fence: the count is seen before the owner. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    while (!trylock(lock)) {
        unsigned owner = sos2_load(&lock->owner);
        if (owner) sos2_thread_wait(&lock->owner, owner, USER_THREAD_WAIT_FOREVER);
    }
    __atomic_sub_fetch(&lock->waiters, 1, __ATOMIC_ACQ_REL);
}

void sos2_unlock(struct sos2_lock *lock) {
    /* Only the owner finds its own id there, and sees its own store. */
    if (__atomic_load_n(&lock->owner, __ATOMIC_RELAXED) != self_id() || !lock->depth) abort();
    if (!--lock->depth) {
        sos2_store(&lock->owner, 0);
        /* The store before the load, which the fence orders: else a waiter
         * counted just now may miss both the free owner and the wake (ARM32,
         * x86 and x64 reorder). */
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (__atomic_load_n(&lock->waiters, __ATOMIC_RELAXED)) sos2_thread_wake(&lock->owner, 1);
    }
}

/* Newlib's static locks and a bounded dynamic pool avoid malloc-lock recursion. */
struct __lock {
    struct sos2_lock lock;
    uint32_t used;
};
struct __lock __lock___sfp_recursive_mutex, __lock___atexit_recursive_mutex,
    __lock___at_quick_exit_mutex, __lock___malloc_recursive_mutex, __lock___env_recursive_mutex,
    __lock___tz_mutex, __lock___dd_hash_mutex, __lock___arc4random_mutex;
static struct __lock libc_locks[512];

void __retarget_lock_init(_LOCK_T *out) {
    for (unsigned i = 0; i < 512; ++i)
        if (sos2_cas(&libc_locks[i].used, 0, 1)) {
            *out = &libc_locks[i];
            return;
        }
    /* Newlib provides no error return for lock allocation; never run unlocked. */
    abort();
}

void __retarget_lock_init_recursive(_LOCK_T *out) { __retarget_lock_init(out); }

void __retarget_lock_close(_LOCK_T lock) {
    if (lock->lock.owner) abort();
    sos2_store(&lock->used, 0);
}

void __retarget_lock_close_recursive(_LOCK_T lock) { __retarget_lock_close(lock); }

void __retarget_lock_acquire(_LOCK_T lock) { sos2_lock(&lock->lock); }

void __retarget_lock_acquire_recursive(_LOCK_T lock) { sos2_lock(&lock->lock); }

int __retarget_lock_try_acquire(_LOCK_T lock) { return trylock(&lock->lock); }

int __retarget_lock_try_acquire_recursive(_LOCK_T lock) { return trylock(&lock->lock); }

void __retarget_lock_release(_LOCK_T lock) { sos2_unlock(&lock->lock); }

void __retarget_lock_release_recursive(_LOCK_T lock) { sos2_unlock(&lock->lock); }

/* A new thread's TLS: the program's template, and in the USER_TLS_LIBRARY
 * bytes program.ld leaves next to the thread pointer, the GL
 * library's (library.h). */
static int init_tls(struct sos2_thread *thread) {
    const struct sos2_library *library = sos2_library_find(sos2_start_block);
    if (library && (library->tls > library->tls_end ||
                    (size_t)(library->tls_end - library->tls) > USER_TLS_LIBRARY))
        return EINVAL;
    thread->tls_pages = (tls_size() + USER_TLS_ALIGN + 4095) / 4096;
    sos2_status mapped = sos2_map(thread->tls_pages, 3);
    if (sos2_failed(mapped)) return -(int)mapped;
    thread->tls = (void *)(uintptr_t)mapped;
    void **tcb = tls_pointer(thread);
    tcb[0] = tcb;
    tcb[1] = thread;
    memcpy((char *)tcb + TLS_BLOCK, __tls_start, __tls_data_end - __tls_start);
    if (library)
        memcpy((char *)tcb + TLS_LIBRARY, library->tls, library->tls_end - library->tls);
    _REENT_INIT_PTR(&thread->reent);
    return 0;
}

void sos2_threads_init(void) {
    struct sos2_thread *main = &threads[0];
    main->used = 1;
    main->tid = 1; /* the first thread's, always */
    /* Cleared by the kernel as the thread ends, as a created thread's. */
    main->completion = main->tid;
    main->stack = (void *)(uintptr_t)sos2_start()->stack;
    main->stack_size = sos2_start()->stack_size;
    if (init_tls(main)) finish(1);
    if (call(SYS_THREAD_TLS, sos2_ptr(tls_pointer(main)), sos2_ptr(&main->completion))) finish(1);
}

pthread_t pthread_self(void) { return self_id(); }

int pthread_equal(pthread_t a, pthread_t b) { return a == b; }

static struct sos2_thread *lookup(pthread_t id) {
    for (unsigned i = 0; i < thread_end; ++i)
        if (threads[i].used && threads[i].tid == id) return &threads[i];
    return NULL;
}

static void release(struct sos2_thread *t) {
    if (t->mapping) call3(SYS_MEMORY_UNMAP, sos2_ptr(t->mapping), t->pages, 0);
    if (t->tls) call3(SYS_MEMORY_UNMAP, sos2_ptr(t->tls), t->tls_pages, 0);
    memset(t, 0, sizeof(*t));
}

/* A thread is gone once the kernel cleared its completion word. */
static void reap_detached(void) {
    for (unsigned i = 1; i < thread_end; ++i) {
        struct sos2_thread *t = &threads[i];
        if (t->used && t->detached && t->tid && !sos2_load(&t->completion)) release(t);
    }
}

/* A new thread's first call. x86's kernel passes the argument in ebx, which
 * no C function takes it from: start.S's sos2_thread_start makes the call. */
void sos2_thread_main(struct sos2_thread *t) { pthread_exit(t->entry(t->argument)); }
#ifdef __i386__
void sos2_thread_start(void);
#else
#define sos2_thread_start sos2_thread_main
#endif

int pthread_create(pthread_t *id, const pthread_attr_t *attr, void *(*entry)(void *),
                   void *argument) {
    if (!id || !entry) return EINVAL;
    if (attr &&
        (!attr->is_initialized || attr->stacksize < 4096 || attr->stacksize > 4 * 1024 * 1024))
        return EINVAL;
    sos2_lock(&registry_lock);
    reap_detached();
    struct sos2_thread *t = NULL;
    for (unsigned i = 1; i < USER_THREAD_MAX; ++i)
        if (!threads[i].used) {
            t = &threads[i];
            if (i >= thread_end) thread_end = i + 1;
            break;
        }
    if (!t) {
        sos2_unlock(&registry_lock);
        return EAGAIN;
    }
    memset(t, 0, sizeof(*t));
    t->used = 1;
    t->entry = entry;
    t->argument = argument;
    t->detached = attr && attr->detachstate == PTHREAD_CREATE_DETACHED;
    unsigned size = attr ? (unsigned)attr->stacksize : 512 * 1024;
    void *stack = attr ? attr->stackaddr : NULL;
    int result = 0;
    if (!stack) {
        size = (size + 4095) & ~4095u;
        t->pages = size / 4096 + 2;
        sos2_status mapping = sos2_map(t->pages, 3);
        if (sos2_failed(mapping)) result = -(int)mapping;
        else {
            t->mapping = (void *)(uintptr_t)mapping;
            stack = (char *)t->mapping + 4096;
            int a = call3(SYS_MEMORY_PROTECT, mapping, 1, 0),
                b = call3(SYS_MEMORY_PROTECT, mapping + 4096 + size, 1, 0);
            if (a < 0 || b < 0) result = -(a < 0 ? a : b);
        }
    }
    t->stack = stack;
    t->stack_size = size;
    if (!result) result = init_tls(t);
    if (!result) {
        struct user_thread_start start = {sos2_ptr(sos2_thread_start), sos2_ptr(t),
                                          sos2_ptr(stack),          size,
                                          sos2_ptr(tls_pointer(t)), sos2_ptr(&t->completion)};
        /* Counted first: it may be gone before the call returns. */
        __atomic_add_fetch(&live_threads, 1, __ATOMIC_RELAXED);
        int created = call(SYS_THREAD_CREATE, sos2_ptr(&start), 0);
        if (created < 0) {
            __atomic_sub_fetch(&live_threads, 1, __ATOMIC_RELAXED);
            result = -created;
        } else {
            *id = created;
            sos2_store(&t->tid, created);
        }
    }
    if (result) release(t);
    sos2_unlock(&registry_lock);
    return result;
}

void pthread_exit(void *value) {
    struct sos2_thread *t = self_thread();
    t->result = value;
    for (unsigned pass = 0; pass < 4; ++pass) {
        int again = 0;
        for (unsigned i = 0; i < SOS2_KEYS; ++i) {
            sos2_lock(&registry_lock);
            void *key_value = (void *)t->keys[i];
            int live = keys[i].used && keys[i].generation == t->key_generations[i];
            void (*destroy)(void *) = live ? keys[i].destroy : NULL;
            if (!live || (key_value && destroy)) t->keys[i] = NULL;
            sos2_unlock(&registry_lock);
            if (key_value && destroy) {
                destroy(key_value);
                again = 1;
            }
        }
        if (!again) break;
    }
    if (!__atomic_sub_fetch(&live_threads, 1, __ATOMIC_ACQ_REL)) {
        sos2_store(&live_threads, 1); /* the exit handlers still run on this one */
        exit(0);
    }
    _reclaim_reent(&t->reent);
    call(SYS_THREAD_EXIT, 0, 0);
    for (;;) { }
}

int pthread_join(pthread_t id, void **value) {
    if (id == pthread_self()) return EDEADLK;
    sos2_lock(&registry_lock);
    struct sos2_thread *t = lookup(id);
    int result = !t ? ESRCH : t->detached || t->joining ? EINVAL : 0;
    if (!result) t->joining = 1;
    sos2_unlock(&registry_lock);
    if (result) return result;
    for (;;) {
        unsigned live = sos2_load(&t->completion);
        if (!live) break;
        sos2_thread_wait(&t->completion, live, USER_THREAD_WAIT_FOREVER);
    }
    /* The kernel freed the thread as it exited; its result is here. */
    sos2_lock(&registry_lock);
    if (value) *value = t->result;
    release(t);
    sos2_unlock(&registry_lock);
    return 0;
}

int pthread_detach(pthread_t id) {
    sos2_lock(&registry_lock);
    struct sos2_thread *t = lookup(id);
    int result = !t ? ESRCH : t->joining || t->detached ? EINVAL : 0;
    if (!result) {
        t->detached = 1;
        reap_detached();
    }
    sos2_unlock(&registry_lock);
    return result;
}

int pthread_getattr_np(pthread_t id, pthread_attr_t *attr) {
    /* The runtime made every stack but the first thread's, which the start
     * block gives (sos2_threads_init). */
    sos2_lock(&registry_lock);
    struct sos2_thread *t = lookup(id);
    if (t) {
        pthread_attr_init(attr);
        attr->stackaddr = t->stack;
        attr->stacksize = t->stack_size;
        if (t->detached) attr->detachstate = PTHREAD_CREATE_DETACHED;
    }
    sos2_unlock(&registry_lock);
    return t ? 0 : ESRCH;
}

int pthread_attr_init(pthread_attr_t *a) {
    memset(a, 0, sizeof(*a));
    a->is_initialized = 1;
    a->stacksize = 512 * 1024;
    a->detachstate = PTHREAD_CREATE_JOINABLE;
    a->contentionscope = PTHREAD_SCOPE_SYSTEM;
    a->inheritsched = PTHREAD_INHERIT_SCHED;
    return 0;
}

int pthread_attr_destroy(pthread_attr_t *a) {
    a->is_initialized = 0;
    return 0;
}

int pthread_attr_setstacksize(pthread_attr_t *a, size_t n) {
    if (n < 4096 || n > 4 * 1024 * 1024) return EINVAL;
    if (a->stackaddr && (n & (USER_STACK_ALIGN - 1))) return EINVAL;
    a->stacksize = n;
    return 0;
}

int pthread_attr_getstacksize(const pthread_attr_t *a, size_t *n) {
    *n = a->stacksize;
    return 0;
}

int pthread_attr_setstack(pthread_attr_t *a, void *p, size_t n) {
    if (!p || (sos2_ptr(p) & (USER_STACK_ALIGN - 1)) || (n & (USER_STACK_ALIGN - 1))) return EINVAL;
    int r = pthread_attr_setstacksize(a, n);
    if (!r) a->stackaddr = p;
    return r;
}

int pthread_attr_getstack(const pthread_attr_t *a, void **p, size_t *n) {
    *p = a->stackaddr;
    *n = a->stacksize;
    return 0;
}

int pthread_attr_setdetachstate(pthread_attr_t *a, int state) {
    if (state != PTHREAD_CREATE_JOINABLE && state != PTHREAD_CREATE_DETACHED) return EINVAL;
    a->detachstate = state;
    return 0;
}

int pthread_attr_getdetachstate(const pthread_attr_t *a, int *state) {
    *state = a->detachstate;
    return 0;
}

int pthread_setname_np(pthread_t, const char *) { return ENOTSUP; }

int sos2_thread_suspend(pthread_t id, struct user_thread_context *context) {
    return call3(SYS_THREAD_CONTROL, id, USER_THREAD_SUSPEND, sos2_ptr(context));
}

int sos2_thread_resume(pthread_t id) {
    return call3(SYS_THREAD_CONTROL, id, USER_THREAD_RESUME, 0);
}

struct once_guard {
    uint32_t *state;
    int done;
};

static void once_cleanup(struct once_guard *guard) {
    if (!guard->done) {
        sos2_store(guard->state, 0);
        sos2_thread_wake(guard->state, UINT32_MAX);
    }
}

int pthread_once(pthread_once_t *once, void (*initialize)(void)) {
    uint32_t *state = (uint32_t *)&once->init_executed;
    for (;;) {
        uint32_t current = sos2_load(state);
        if (current == 2) return 0;
        if (current == 0 && sos2_cas(state, 0, 1)) {
            struct once_guard guard __attribute__((cleanup(once_cleanup))) = {state, 0};
            initialize();
            guard.done = 1;
            sos2_store(state, 2);
            sos2_thread_wake(state, UINT32_MAX);
            return 0;
        }
        if (current == 1) sos2_thread_wait(state, 1, USER_THREAD_WAIT_FOREVER);
    }
}

int pthread_key_create(pthread_key_t *key, void (*destroy)(void *)) {
    sos2_lock(&registry_lock);
    int r = EAGAIN;
    for (unsigned i = 0; i < SOS2_KEYS; ++i)
        if (!keys[i].used) {
            keys[i].destroy = destroy;
            __atomic_store_n(&keys[i].generation, keys[i].generation + 1, __ATOMIC_RELEASE);
            __atomic_store_n(&keys[i].used, 1, __ATOMIC_RELEASE);
            *key = i;
            r = 0;
            break;
        }
    sos2_unlock(&registry_lock);
    return r;
}

int pthread_key_delete(pthread_key_t key) {
    sos2_lock(&registry_lock);
    int r = key >= SOS2_KEYS || !keys[key].used ? EINVAL : 0;
    if (!r) __atomic_store_n(&keys[key].used, 0, __ATOMIC_RELEASE);
    sos2_unlock(&registry_lock);
    return r;
}

/* Without the registry's lock: WebKit asks on every Thread::current(). A
 * thread's values are its own, and a key's generation tells a value set under
 * it from one set before it was deleted and created again; using a key while
 * another thread deletes it is undefined, as in POSIX. */
void *pthread_getspecific(pthread_key_t key) {
    struct sos2_thread *t = self_thread();
    if (key >= SOS2_KEYS) return NULL;
    if (!__atomic_load_n(&keys[key].used, __ATOMIC_ACQUIRE)) return NULL;
    unsigned generation = __atomic_load_n(&keys[key].generation, __ATOMIC_ACQUIRE);
    return t->key_generations[key] == generation ? (void *)t->keys[key] : NULL;
}

int pthread_setspecific(pthread_key_t key, const void *value) {
    sos2_lock(&registry_lock);
    int r = key >= SOS2_KEYS || !keys[key].used ? EINVAL : 0;
    if (!r) {
        struct sos2_thread *t = self_thread();
        t->keys[key] = value;
        t->key_generations[key] = keys[key].generation;
    }
    sos2_unlock(&registry_lock);
    return r;
}

/* Starts a timed wait until at on a clock. Without the wall clock,
 * CLOCK_REALTIME reads the monotonic clock (clock_gettime), so a deadline
 * taken from it is waited out on that clock: one that has passed fails at
 * once, as a caller's loop expects. */
int sos2_deadline_start(struct sos2_deadline *d, clockid_t clock, const struct timespec *at) {
    if (!at || (clock != CLOCK_MONOTONIC && clock != CLOCK_REALTIME) || at->tv_sec < 0 ||
        at->tv_nsec < 0 || at->tv_nsec >= 1000000000)
        return EINVAL;
    d->kind = clock == CLOCK_REALTIME && sos2_clock_read(USER_CLOCK_REALTIME, &d->now) >= 0
                  ? USER_CLOCK_REALTIME
                  : USER_CLOCK_MONOTONIC;
    if (d->kind == USER_CLOCK_MONOTONIC) d->now = sos2_clock(USER_CLOCK_MONOTONIC);
    d->end = sos2_timespec_us(at);
    return 0;
}

/* Sleeps while word is seen, until the deadline if there is one. Returns 0
 * when the caller is to look again, or an errno value. */
int sos2_deadline_wait(struct sos2_deadline *d, uint32_t *word, uint32_t seen) {
    uint32_t us = USER_THREAD_WAIT_FOREVER;
    int status = 0;
    if (d) {
        if (!d->now) status = sos2_clock_read(d->kind, &d->now);
        if (status < 0) return -status;
        if (d->now >= d->end) return ETIMEDOUT;
        us = d->end - d->now >= UINT32_MAX ? UINT32_MAX - 1 : (uint32_t)(d->end - d->now);
        d->now = 0;
    }
    status = sos2_thread_wait(word, seen, us);
    return status == -EAGAIN || status == -ETIMEDOUT ? 0 : -status;
}

#define HANDLE_INDEX_MASK 0x3ffu
#define HANDLE_GEN_SHIFT  10
#define HANDLE_GEN_MAX    0x3ffffeu

/* The objects behind handles: tables of slots. A handle holds its slot's
 * index and generation, so that one used after its object was destroyed
 * finds nothing. The handle and every call under way hold a reference; the
 * last to go frees the slot, such as an in-flight notify's or that of a
 * waiter woken before the destroy which has yet to run. */
struct slot {
    uint32_t used, refs, generation;
};

struct table {
    void *slots; /* each starts with its struct slot */
    unsigned count, size;
};

static struct slot *slot_at(const struct table *table, unsigned index) {
    return (void *)((char *)table->slots + index * table->size);
}

/* A free slot, zeroed, which no handle finds before slot_open(). */
static void *slot_take(const struct table *table) {
    for (unsigned i = 0; i < table->count; ++i) {
        struct slot *slot = slot_at(table, i);
        if (!sos2_cas(&slot->used, 0, 1)) continue;
        memset(slot + 1, 0, table->size - sizeof(*slot));
        return slot;
    }
    return NULL;
}

/* A taken slot's handle. */
static uint32_t slot_open(const struct table *table, struct slot *slot) {
    uint32_t generation = slot->generation >= HANDLE_GEN_MAX ? 1 : slot->generation + 1;
    unsigned index = (unsigned)((char *)slot - (char *)table->slots) / table->size;
    sos2_store(&slot->generation, generation);
    sos2_store(&slot->refs, 1);
    return generation << HANDLE_GEN_SHIFT | (index + 1);
}

static void slot_put(struct slot *slot, unsigned refs) {
    if (!__atomic_sub_fetch(&slot->refs, refs, __ATOMIC_ACQ_REL)) sos2_store(&slot->used, 0);
}

/* After an attempt to destroy an object, whose handle is cleared if result
 * is 0: drops the caller's reference, and then the handle's. */
static int slot_close(struct slot *slot, int result) {
    slot_put(slot, result ? 1 : 2);
    return result;
}

/* The object of a handle, with a reference. */
static void *slot_get(const struct table *table, uint32_t handle) {
    unsigned index = handle & HANDLE_INDEX_MASK;
    uint32_t generation = handle >> HANDLE_GEN_SHIFT;
    if (!index || index > table->count || !generation || generation > HANDLE_GEN_MAX) return NULL;
    struct slot *slot = slot_at(table, index - 1);
    uint32_t refs = sos2_load(&slot->refs);
    while (refs)
        if (__atomic_compare_exchange_n(&slot->refs, &refs, refs + 1, 0, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            if (sos2_load(&slot->generation) == generation) return slot;
            slot_put(slot, 1);
            return NULL;
        }
    return NULL;
}

/* The same for conditions and reader-writer locks, whose static initializer
 * (all ones) is given its object here, on first use. */
static void *slot_get_static(const struct table *table, uint32_t *handle) {
    if (sos2_load(handle) == UINT32_MAX) {
        struct slot *slot = slot_take(table);
        if (!slot) return NULL;
        if (!sos2_cas(handle, UINT32_MAX, slot_open(table, slot))) slot_put(slot, 1);
    }
    return slot_get(table, sos2_load(handle));
}

/* Normal and default mutexes (including PTHREAD_MUTEX_INITIALIZER and
 * std::mutex) are locked in place, their word a futex (free, held, or held
 * with waiters), taking no table slot. Recursive and error-checking mutexes
 * take one for their type, owner and depth. */
enum {
    IN_PLACE_FREE = UINT32_MAX,
    IN_PLACE_HELD = UINT32_MAX - 1,
    IN_PLACE_WAITED = UINT32_MAX - 2
};

_Static_assert((HANDLE_GEN_MAX << HANDLE_GEN_SHIFT | HANDLE_INDEX_MASK) < IN_PLACE_WAITED,
               "tagged handles must stay below in-place mutex states");

static struct mutex {
    struct slot slot;
    int type;
    struct sos2_lock lock;
} mutex_slots[512];
static const struct table mutexes = {mutex_slots, 512, sizeof(*mutex_slots)};

static bool in_place(pthread_mutex_t *handle) { return sos2_load(handle) >= IN_PLACE_WAITED; }

/* Takes an in-place mutex if it was free, marked waited for, so that its
 * unlock wakes whoever else waits. */
static bool take_in_place(pthread_mutex_t *handle) {
    return __atomic_exchange_n(handle, IN_PLACE_WAITED, __ATOMIC_ACQUIRE) == IN_PLACE_FREE;
}

/* Whether the calling thread holds a mutex that it may not lock again. */
static bool relock(struct mutex *m) {
    return m->type != PTHREAD_MUTEX_RECURSIVE && sos2_load(&m->lock.owner) == self_id();
}

int pthread_mutex_init(pthread_mutex_t *handle, const pthread_mutexattr_t *attr) {
    if (attr && (!attr->is_initialized || attr->type < 0 || attr->type > PTHREAD_MUTEX_DEFAULT))
        return EINVAL;
    int type = attr ? attr->type : PTHREAD_MUTEX_NORMAL;
    if (type == PTHREAD_MUTEX_NORMAL || type == PTHREAD_MUTEX_DEFAULT) {
        sos2_store(handle, IN_PLACE_FREE);
        return 0;
    }
    struct mutex *m = slot_take(&mutexes);
    if (!m) return EAGAIN;
    m->type = type;
    sos2_store(handle, slot_open(&mutexes, &m->slot));
    return 0;
}

int pthread_mutex_destroy(pthread_mutex_t *handle) {
    if (in_place(handle)) return sos2_cas(handle, IN_PLACE_FREE, 0) ? 0 : EBUSY;
    uint32_t raw = sos2_load(handle);
    struct mutex *m = slot_get(&mutexes, raw);
    if (!m) return EINVAL;
    int r = EBUSY;
    if (trylock(&m->lock)) {
        if (m->lock.depth == 1 && !__atomic_load_n(&m->lock.waiters, __ATOMIC_SEQ_CST))
            r = sos2_cas(handle, raw, 0) ? 0 : EINVAL;
        sos2_unlock(&m->lock);
    }
    return slot_close(&m->slot, r);
}

int pthread_mutex_lock(pthread_mutex_t *handle) {
    if (in_place(handle)) {
        if (!sos2_cas(handle, IN_PLACE_FREE, IN_PLACE_HELD))
            while (!take_in_place(handle))
                sos2_thread_wait(handle, IN_PLACE_WAITED, USER_THREAD_WAIT_FOREVER);
        return 0;
    }
    struct mutex *m = slot_get(&mutexes, sos2_load(handle));
    if (!m) return EINVAL;
    bool deadlock = relock(m);
    if (!deadlock) sos2_lock(&m->lock);
    slot_put(&m->slot, 1);
    return deadlock ? EDEADLK : 0;
}

int pthread_mutex_trylock(pthread_mutex_t *handle) {
    if (in_place(handle)) return sos2_cas(handle, IN_PLACE_FREE, IN_PLACE_HELD) ? 0 : EBUSY;
    struct mutex *m = slot_get(&mutexes, sos2_load(handle));
    if (!m) return EINVAL;
    int r = relock(m) || !trylock(&m->lock) ? EBUSY : 0;
    slot_put(&m->slot, 1);
    return r;
}

int pthread_mutex_unlock(pthread_mutex_t *handle) {
    if (in_place(handle)) {
        uint32_t was = __atomic_exchange_n(handle, IN_PLACE_FREE, __ATOMIC_RELEASE);
        if (was == IN_PLACE_WAITED) sos2_thread_wake(handle, 1);
        return was == IN_PLACE_FREE ? EPERM : 0;
    }
    struct mutex *m = slot_get(&mutexes, sos2_load(handle));
    if (!m) return EINVAL;
    int r = 0;
    if (sos2_load(&m->lock.owner) != self_id()) r = EPERM;
    else sos2_unlock(&m->lock);
    slot_put(&m->slot, 1);
    return r;
}

int pthread_mutex_timedlock(pthread_mutex_t *handle, const struct timespec *deadline) {
    bool place = in_place(handle);
    struct mutex *m = place ? NULL : slot_get(&mutexes, sos2_load(handle));
    if (!place && !m) return EINVAL;
    int r = 0;
    if (m && relock(m)) r = EDEADLK;
    else if (!(place ? sos2_cas(handle, IN_PLACE_FREE, IN_PLACE_HELD) : trylock(&m->lock))) {
        struct sos2_deadline end;
        r = sos2_deadline_start(&end, CLOCK_REALTIME, deadline);
        if (m) {
            __atomic_add_fetch(&m->lock.waiters, 1, __ATOMIC_ACQ_REL);
            __atomic_thread_fence(__ATOMIC_SEQ_CST); /* as in sos2_lock */
        }
        while (!r && (place ? !take_in_place(handle) : !trylock(&m->lock))) {
            uint32_t *word = place ? handle : &m->lock.owner;
            uint32_t seen = place ? IN_PLACE_WAITED : sos2_load(word);
            if (seen) r = sos2_deadline_wait(&end, word, seen);
        }
        if (m) __atomic_sub_fetch(&m->lock.waiters, 1, __ATOMIC_ACQ_REL);
    }
    if (m) slot_put(&m->slot, 1);
    return r;
}

int pthread_mutexattr_init(pthread_mutexattr_t *a) {
    memset(a, 0, sizeof(*a));
    a->is_initialized = 1;
    return 0;
}

int pthread_mutexattr_destroy(pthread_mutexattr_t *a) {
    a->is_initialized = 0;
    return 0;
}

int pthread_mutexattr_settype(pthread_mutexattr_t *a, int type) {
    if (type < 0 || type > PTHREAD_MUTEX_DEFAULT) return EINVAL;
    a->type = type;
    return 0;
}

int pthread_mutexattr_gettype(const pthread_mutexattr_t *a, int *type) {
    *type = a->type;
    return 0;
}

static struct condition {
    struct slot slot;
    uint32_t sequence;
    bool monotonic; /* the clock of its timed waits */
} condition_slots[512];
static const struct table conditions = {condition_slots, 512, sizeof(*condition_slots)};

int pthread_cond_init(pthread_cond_t *handle, const pthread_condattr_t *attr) {
    struct condition *c = slot_take(&conditions);
    if (!c) return EAGAIN;
    c->monotonic = attr && attr->clock == CLOCK_MONOTONIC;
    sos2_store(handle, slot_open(&conditions, &c->slot));
    return 0;
}

int pthread_cond_destroy(pthread_cond_t *handle) {
    if (sos2_cas(handle, UINT32_MAX, 0)) return 0;
    uint32_t raw = sos2_load(handle);
    struct condition *c = slot_get(&conditions, raw);
    if (!c) return EINVAL;
    return slot_close(&c->slot, sos2_cas(handle, raw, 0) ? 0 : EINVAL);
}

static int notify(pthread_cond_t *handle, unsigned count) {
    struct condition *c = slot_get_static(&conditions, handle);
    if (!c) return EINVAL;
    __atomic_add_fetch(&c->sequence, 1, __ATOMIC_RELEASE);
    sos2_thread_wake(&c->sequence, count);
    slot_put(&c->slot, 1);
    return 0;
}

int pthread_cond_signal(pthread_cond_t *c) { return notify(c, 1); }

int pthread_cond_broadcast(pthread_cond_t *c) { return notify(c, UINT32_MAX); }

/* Until the deadline on clock, or on the condition's own if use_own; without
 * a deadline, for good. */
static int wait_condition(pthread_cond_t *handle, pthread_mutex_t *m, bool use_own,
                          clockid_t clock, const struct timespec *deadline) {
    struct condition *c = slot_get_static(&conditions, handle);
    if (!c) return EINVAL;
    if (use_own) clock = c->monotonic ? CLOCK_MONOTONIC : CLOCK_REALTIME;
    struct sos2_deadline end;
    int r = deadline ? sos2_deadline_start(&end, clock, deadline) : 0;
    uint32_t sequence = sos2_load(&c->sequence);
    if (!r) r = pthread_mutex_unlock(m);
    bool unlocked = !r;
    while (!r && sos2_load(&c->sequence) == sequence)
        r = sos2_deadline_wait(deadline ? &end : NULL, &c->sequence, sequence);
    slot_put(&c->slot, 1);
    int locked = unlocked ? pthread_mutex_lock(m) : 0;
    return locked ? locked : r;
}

int pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m) {
    return wait_condition(c, m, false, CLOCK_REALTIME, NULL);
}

int pthread_cond_timedwait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *deadline) {
    if (!deadline) return EINVAL;
    return wait_condition(c, m, true, CLOCK_REALTIME, deadline);
}

int pthread_cond_clockwait(pthread_cond_t *c, pthread_mutex_t *m, clockid_t clock,
                           const struct timespec *deadline) {
    if (!deadline) return EINVAL;
    return wait_condition(c, m, false, clock, deadline);
}

int pthread_condattr_init(pthread_condattr_t *a) {
    memset(a, 0, sizeof(*a));
    a->is_initialized = 1;
    a->clock = CLOCK_REALTIME;
    return 0;
}

int pthread_condattr_destroy(pthread_condattr_t *a) {
    a->is_initialized = 0;
    return 0;
}

int pthread_condattr_setclock(pthread_condattr_t *a, clockid_t clock) {
    if (clock != CLOCK_MONOTONIC && clock != CLOCK_REALTIME) return EINVAL;
    a->clock = clock;
    return 0;
}

int pthread_condattr_getclock(const pthread_condattr_t *a, clockid_t *clock) {
    *clock = a->clock;
    return 0;
}

/* Reader-writer locks: one state word, the writer bit or a reader count.
 * Readers share the lock whenever no writer holds it, so a thread may take
 * read locks recursively. Waiters sleep on the state word. */
#define RWLOCK_WRITER 0x80000000u

static struct rwlock {
    struct slot slot;
    uint32_t state, waiters;
} rwlock_slots[512];
static const struct table rwlocks = {rwlock_slots, 512, sizeof(*rwlock_slots)};

int pthread_rwlock_init(pthread_rwlock_t *handle, const pthread_rwlockattr_t *) {
    struct rwlock *l = slot_take(&rwlocks);
    if (!l) return EAGAIN;
    sos2_store(handle, slot_open(&rwlocks, &l->slot));
    return 0;
}

int pthread_rwlock_destroy(pthread_rwlock_t *handle) {
    if (sos2_cas(handle, UINT32_MAX, 0)) return 0;
    uint32_t raw = sos2_load(handle);
    struct rwlock *l = slot_get(&rwlocks, raw);
    if (!l) return EINVAL;
    int r = EBUSY;
    if (sos2_cas(&l->state, 0, RWLOCK_WRITER)) {
        if (!__atomic_load_n(&l->waiters, __ATOMIC_SEQ_CST))
            r = sos2_cas(handle, raw, 0) ? 0 : EINVAL;
        __atomic_store_n(&l->state, 0, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&l->waiters, __ATOMIC_SEQ_CST))
            sos2_thread_wake(&l->state, UINT32_MAX);
    }
    return slot_close(&l->slot, r);
}

static int rwlock_acquire(pthread_rwlock_t *handle, bool write, bool wait) {
    struct rwlock *l = slot_get_static(&rwlocks, handle);
    if (!l) return EINVAL;
    int r = 0;
    for (;;) {
        uint32_t state = sos2_load(&l->state);
        if (!write && state == RWLOCK_WRITER - 1) r = EAGAIN;
        else if (write ? !state : !(state & RWLOCK_WRITER)) {
            if (!sos2_cas(&l->state, state, write ? RWLOCK_WRITER : state + 1)) continue;
        } else if (!wait) r = EBUSY;
        else {
            __atomic_add_fetch(&l->waiters, 1, __ATOMIC_SEQ_CST);
            if (__atomic_load_n(&l->state, __ATOMIC_SEQ_CST) == state)
                sos2_thread_wait(&l->state, state, USER_THREAD_WAIT_FOREVER);
            __atomic_sub_fetch(&l->waiters, 1, __ATOMIC_ACQ_REL);
            continue;
        }
        slot_put(&l->slot, 1);
        return r;
    }
}

int pthread_rwlock_rdlock(pthread_rwlock_t *l) { return rwlock_acquire(l, false, true); }

int pthread_rwlock_tryrdlock(pthread_rwlock_t *l) { return rwlock_acquire(l, false, false); }

int pthread_rwlock_wrlock(pthread_rwlock_t *l) { return rwlock_acquire(l, true, true); }

int pthread_rwlock_trywrlock(pthread_rwlock_t *l) { return rwlock_acquire(l, true, false); }

int pthread_rwlock_unlock(pthread_rwlock_t *handle) {
    struct rwlock *l = slot_get_static(&rwlocks, handle);
    if (!l) return EINVAL;
    uint32_t state = sos2_load(&l->state);
    while (state && !__atomic_compare_exchange_n(&l->state, &state,
                                                 state == RWLOCK_WRITER ? 0 : state - 1, 0,
                                                 __ATOMIC_SEQ_CST, __ATOMIC_ACQUIRE)) { }
    if (state && __atomic_load_n(&l->waiters, __ATOMIC_SEQ_CST))
        sos2_thread_wake(&l->state, UINT32_MAX);
    slot_put(&l->slot, 1);
    return state ? 0 : EPERM;
}

/* Barriers: the last thread to arrive resets the count, then advances the
 * round that the others sleep on. */
static struct barrier {
    struct slot slot;
    uint32_t count, arrived, round;
    struct sos2_lock lock;
} barrier_slots[64];
static const struct table barriers = {barrier_slots, 64, sizeof(*barrier_slots)};

int pthread_barrier_init(pthread_barrier_t *handle, const pthread_barrierattr_t *, unsigned count) {
    if (!count) return EINVAL;
    struct barrier *b = slot_take(&barriers);
    if (!b) return EAGAIN;
    b->count = count;
    sos2_store(handle, slot_open(&barriers, &b->slot));
    return 0;
}

int pthread_barrier_destroy(pthread_barrier_t *handle) {
    uint32_t raw = sos2_load(handle);
    struct barrier *b = slot_get(&barriers, raw);
    if (!b) return EINVAL;
    sos2_lock(&b->lock);
    int r = b->arrived ? EBUSY : sos2_cas(handle, raw, 0) ? 0 : EINVAL;
    sos2_unlock(&b->lock);
    return slot_close(&b->slot, r);
}

int pthread_barrier_wait(pthread_barrier_t *handle) {
    struct barrier *b = slot_get(&barriers, sos2_load(handle));
    if (!b) return EINVAL;
    /* An arrival must join the round it sampled. With more callers than
     * participants, the next round can start before anyone wakes. */
    sos2_lock(&b->lock);
    uint32_t round = sos2_load(&b->round);
    bool last = ++b->arrived == b->count;
    if (last) {
        b->arrived = 0;
        sos2_store(&b->round, round + 1);
    }
    sos2_unlock(&b->lock);
    if (last) sos2_thread_wake(&b->round, UINT32_MAX);
    else
        while (sos2_load(&b->round) == round)
            sos2_thread_wait(&b->round, round, USER_THREAD_WAIT_FOREVER);
    slot_put(&b->slot, 1);
    return last ? PTHREAD_BARRIER_SERIAL_THREAD : 0;
}
