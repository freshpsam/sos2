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

static struct {
    unsigned used, generation;
    void (*destroy)(void *);
} keys[SOS2_KEYS];

extern char __tls_start[], __tls_data_end[], __tls_end[];

/* Variant 1 TLS, as both ARM ABIs specify: the thread pointer addresses a
 * TCB_SIZE-byte TCB, whose first word points to the thread's struct
 * sos2_thread, and the TLS block follows it at the block's alignment.
 * x64's and x86's are variant 2: the TLS block ends at the thread pointer
 * (the base of x64's FS, of x86's GS), aligned, and the TCB's first word
 * there points to itself, its second to the thread's struct sos2_thread.
 * The block's alignment is USER_TLS_ALIGN, which the linker scripts check. */
#if defined(__x86_64__) || defined(__i386__)
#define TLS_VARIANT_2 1
#endif

/* The GL library's USER_TLS_LIBRARY bytes next to the thread pointer
 * (library.h): an input section of their own, which the linker scripts
 * place first in the program's TLS on ARM and last on x64 and x86. Padding
 * there in the scripts alone is not enough: ld leaves it out of the TLS
 * offsets when no input section shares its output section. */
#ifdef TLS_VARIANT_2
#define LIBRARY_TLS_TYPE "@nobits"
#else
#define LIBRARY_TLS_TYPE "%progbits"
#endif
__asm__(".section .sos2.library_tls,\"awT\"," LIBRARY_TLS_TYPE
        "\n\t.p2align 4\n\t.space 256\n\t.previous");
_Static_assert(USER_TLS_LIBRARY == 256 && USER_TLS_ALIGN == 16,
               "the reserve above, and the linker scripts");
#ifdef __x86_64__
#define TCB_SIZE 16

static inline void *thread_pointer(void) {
    void *pointer;
    __asm__("movq %%fs:0, %0" : "=r"(pointer));
    return pointer;
}
#elif defined(__i386__)
#define TCB_SIZE 8

static inline void *thread_pointer(void) {
    void *pointer;
    __asm__("movl %%gs:0, %0" : "=r"(pointer));
    return pointer;
}
#elif defined(__aarch64__)
#define TCB_SIZE 16

static inline void *thread_pointer(void) {
    void *pointer;
    __asm__("mrs %0, tpidr_el0" : "=r"(pointer));
    return pointer;
}
#else
#define TCB_SIZE 8
static inline void *thread_pointer(void) {
    void *pointer;
    __asm__("mrc p15, 0, %0, c13, c0, 3" : "=r"(pointer)); /* TPIDRURO */
    return pointer;
}
#endif
/* The TCB, rounded up to the block's alignment. */
_Static_assert(TCB_SIZE <= USER_TLS_ALIGN, "a TCB within the TLS alignment");
#define TLS_HEADER USER_TLS_ALIGN

#ifdef TLS_VARIANT_2
/* The TLS block's size, rounded to its alignment as ld rounds it: the
 * thread pointer's offset from the block's start. */
static inline uintptr_t tls_block(void) {
    return ((uintptr_t)(__tls_end - __tls_start) + USER_TLS_ALIGN - 1) &
           ~(uintptr_t)(USER_TLS_ALIGN - 1);
}

/* The thread pointer in a thread's TLS pages: the first aligned address
 * with room for the block below it. */
static inline void *tls_pointer(const struct sos2_thread *t) {
    return (void *)(((uintptr_t)t->tls + tls_block() + USER_TLS_ALIGN - 1) &
                    ~(uintptr_t)(USER_TLS_ALIGN - 1));
}
#else
/* ARM's: the TLS pages' start, the TCB. */
static inline void *tls_pointer(const struct sos2_thread *t) { return t->tls; }
#endif

/* ARM ELF general-dynamic TLS uses a module/offset pair even in static PIC
 * libraries. There is exactly one TLS module in a native SOS2 executable.
 * x86's GNU dialect passes the pair's address in eax. */
#ifdef TLS_VARIANT_2
#ifdef __i386__
__attribute__((regparm(1))) void *___tls_get_addr(const sos2_word index[2]) {
#else
void *__tls_get_addr(const sos2_word index[2]) {
#endif
    char *pointer = thread_pointer();
    if (index[0] != 1 || index[1] > (uintptr_t)(__tls_end - __tls_start)) abort();
    return pointer - tls_block() + index[1];
}

static inline struct sos2_thread *self_thread(void) {
    struct sos2_thread *thread;
#ifdef __i386__
    __asm__("movl %%gs:4, %0" : "=r"(thread));
#else
    __asm__("movq %%fs:8, %0" : "=r"(thread));
#endif
    return thread;
}
#else
void *__tls_get_addr(const sos2_word index[2]) {
    void *pointer = thread_pointer();
    if (!pointer || index[0] != 1 || index[1] > (uintptr_t)(__tls_end - __tls_start)) abort();
    return (char *)pointer + TLS_HEADER + index[1];
}

static inline struct sos2_thread *self_thread(void) {
    void *pointer = thread_pointer();
    return pointer ? *(struct sos2_thread **)pointer : NULL;
}
#endif

/* A thread's own id is its completion word, which the kernel set before the
 * thread ran and clears only once it is gone: a plain load, and no call. Only
 * the first thread, 1, runs without a record, before sos2_threads_init gave
 * it one. Inline below: every lock and key lookup asks, 1.5% of YouTube's
 * main thread on the Nexus 5 as calls. */
static inline unsigned self_id(void) {
    struct sos2_thread *t = self_thread();
    return t ? __atomic_load_n(&t->completion, __ATOMIC_RELAXED) : 1;
}

struct sos2_thread *sos2_self(void) { return self_thread(); }
static struct _reent bootstrap = _REENT_INIT(bootstrap);

struct _reent *__getreent(void) {
    struct sos2_thread *t = sos2_self();
    return t ? &t->reent : &bootstrap;
}

int sos2_trylock(struct sos2_lock *lock) {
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
    if (sos2_trylock(lock)) return;
    __atomic_add_fetch(&lock->waiters, 1, __ATOMIC_ACQ_REL);
    /* Pairs with sos2_unlock's fence: the count is seen before the owner. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    while (!sos2_trylock(lock)) {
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

int __retarget_lock_try_acquire(_LOCK_T lock) { return sos2_trylock(&lock->lock); }

int __retarget_lock_try_acquire_recursive(_LOCK_T lock) { return sos2_trylock(&lock->lock); }

void __retarget_lock_release(_LOCK_T lock) { sos2_unlock(&lock->lock); }

void __retarget_lock_release_recursive(_LOCK_T lock) { sos2_unlock(&lock->lock); }

/* A new thread's TLS: the program's template, and in the USER_TLS_LIBRARY
 * bytes the linker scripts leave next to the thread pointer, the GL
 * library's (library.h). */
static int init_tls(struct sos2_thread *thread) {
    const struct sos2_library *library = sos2_library_find(sos2_start_block);
    if (library && (library->tls > library->tls_end ||
                    (size_t)(library->tls_end - library->tls) > USER_TLS_LIBRARY))
        return EINVAL;
#ifdef TLS_VARIANT_2
    uintptr_t block = tls_block();
    thread->tls_pages = (block + USER_TLS_ALIGN + TCB_SIZE + 4095) / 4096;
    sos2_status mapped = sos2_map(thread->tls_pages, 3);
    if (sos2_failed(mapped)) return -(int)mapped;
    thread->tls = (void *)(uintptr_t)mapped;
    void **tcb = tls_pointer(thread);
    tcb[0] = tcb;
    tcb[1] = thread;
    memcpy((char *)tcb - block, __tls_start, __tls_data_end - __tls_start);
    if (library)
        memcpy((char *)tcb - USER_TLS_LIBRARY, library->tls, library->tls_end - library->tls);
    _REENT_INIT_PTR(&thread->reent);
    return 0;
#endif
    unsigned size = __tls_end - __tls_start;
    thread->tls_pages = (TLS_HEADER + size + 4095) / 4096;
    sos2_status result = sos2_map(thread->tls_pages, 3);
    if (sos2_failed(result)) return -(int)result;
    thread->tls = (void *)(uintptr_t)result;
    *(struct sos2_thread **)thread->tls = thread;
    memcpy((char *)thread->tls + TLS_HEADER, __tls_start, __tls_data_end - __tls_start);
    if (library)
        memcpy((char *)thread->tls + TLS_HEADER, library->tls, library->tls_end - library->tls);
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
#ifdef __i386__
void sos2_thread_main(struct sos2_thread *t) { pthread_exit(t->entry(t->argument)); }

void sos2_thread_start(void);
#define THREAD_ENTRY sos2_thread_start
#else
static void trampoline(struct sos2_thread *t) { pthread_exit(t->entry(t->argument)); }

#define THREAD_ENTRY trampoline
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
        struct user_thread_start start = {sos2_ptr(THREAD_ENTRY),   sos2_ptr(t),
                                          sos2_ptr(stack),          size,
                                          sos2_ptr(tls_pointer(t)), sos2_ptr(&t->completion)};
        int created = call(SYS_THREAD_CREATE, sos2_ptr(&start), 0);
        if (created < 0) result = -created;
        else {
            *id = created;
            sos2_store(&t->tid, created);
        }
    }
    if (result) release(t);
    sos2_unlock(&registry_lock);
    return result;
}

void pthread_exit(void *value) {
    struct sos2_thread *t = sos2_self();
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

int pthread_attr_getguardsize(const pthread_attr_t *a, size_t *size) {
    *size = a->stackaddr ? 0 : 4096;
    return 0;
}

int pthread_attr_setguardsize(pthread_attr_t *a, size_t size) {
    (void)a;
    return size == 4096 ? 0 : ENOTSUP;
}

int pthread_attr_setscope(pthread_attr_t *a, int scope) {
    if (scope != PTHREAD_SCOPE_SYSTEM) return ENOTSUP;
    a->contentionscope = scope;
    return 0;
}

int pthread_setname_np(pthread_t id, const char *name) {
    (void)id;
    (void)name;
    return ENOTSUP;
}

int sos2_thread_suspend(pthread_t id, struct user_thread_context *context) {
    return call(SYS_THREAD_SUSPEND, id, sos2_ptr(context));
}

int sos2_thread_resume(pthread_t id) { return call(SYS_THREAD_RESUME, id, 0); }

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
    if (key >= SOS2_KEYS || !t) return NULL;
    if (!__atomic_load_n(&keys[key].used, __ATOMIC_ACQUIRE)) return NULL;
    unsigned generation = __atomic_load_n(&keys[key].generation, __ATOMIC_ACQUIRE);
    return t->key_generations[key] == generation ? (void *)t->keys[key] : NULL;
}

int pthread_setspecific(pthread_key_t key, const void *value) {
    sos2_lock(&registry_lock);
    int r = key >= SOS2_KEYS || !keys[key].used ? EINVAL : 0;
    if (!r) {
        struct sos2_thread *t = sos2_self();
        t->keys[key] = value;
        t->key_generations[key] = keys[key].generation;
    }
    sos2_unlock(&registry_lock);
    return r;
}

#define OBJECTS           512
#define HANDLE_INDEX_MASK 0x3ffu
#define HANDLE_GEN_SHIFT  10
#define HANDLE_GEN_MAX    0x3ffffeu

static inline uint32_t handle_make(unsigned index, uint32_t generation) {
    return (generation << HANDLE_GEN_SHIFT) | (index + 1);
}

static inline unsigned handle_index(uint32_t handle) { return handle & HANDLE_INDEX_MASK; }

static inline uint32_t handle_generation(uint32_t handle) { return handle >> HANDLE_GEN_SHIFT; }

static inline uint32_t next_generation(uint32_t generation) {
    return generation >= HANDLE_GEN_MAX ? 1 : generation + 1;
}

/* Normal and default mutexes (including PTHREAD_MUTEX_INITIALIZER and
 * std::mutex) are locked in place, their word a futex (free, held, or held
 * with waiters), taking no table slot. Recursive and error-checking mutexes
 * take a generation-tagged slot for their type, owner and depth. */
enum {
    IN_PLACE_FREE = UINT32_MAX,
    IN_PLACE_HELD = UINT32_MAX - 1,
    IN_PLACE_WAITED = UINT32_MAX - 2
};

_Static_assert(((HANDLE_GEN_MAX << HANDLE_GEN_SHIFT) | OBJECTS) < IN_PLACE_WAITED,
               "tagged handles must stay below in-place mutex states");

static struct mutex {
    uint32_t used, refs, generation;
    int type;
    struct sos2_lock lock;
} mutexes[OBJECTS];

static struct condition {
    uint32_t used, refs, generation, sequence, waiters;
    clockid_t clock;
} conditions[OBJECTS];

static uint32_t allocate_mutex(int type) {
    for (unsigned i = 0; i < OBJECTS; ++i)
        if (sos2_cas(&mutexes[i].used, 0, 1)) {
            uint32_t generation = next_generation(mutexes[i].generation);
            mutexes[i].type = type;
            mutexes[i].lock = (struct sos2_lock){0};
            __atomic_store_n(&mutexes[i].generation, generation, __ATOMIC_RELEASE);
            __atomic_store_n(&mutexes[i].refs, 1, __ATOMIC_RELEASE);
            return handle_make(i, generation);
        }
    return 0;
}

static void mutex_release(struct mutex *m) {
    if (__atomic_sub_fetch(&m->refs, 1, __ATOMIC_ACQ_REL) == 0) sos2_store(&m->used, 0);
}

static struct mutex *mutex_acquire(pthread_mutex_t *handle, uint32_t *out_raw) {
    uint32_t raw = sos2_load(handle);
    unsigned index = handle_index(raw);
    uint32_t generation = handle_generation(raw);
    if (!index || index > OBJECTS || !generation || generation > HANDLE_GEN_MAX) return NULL;
    struct mutex *m = &mutexes[index - 1];
    uint32_t refs = __atomic_load_n(&m->refs, __ATOMIC_ACQUIRE);
    while (refs) {
        if (__atomic_compare_exchange_n(&m->refs, &refs, refs + 1, 0, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            if (__atomic_load_n(&m->generation, __ATOMIC_ACQUIRE) != generation) {
                mutex_release(m);
                return NULL;
            }
            if (out_raw) *out_raw = raw;
            return m;
        }
    }
    return NULL;
}

static bool in_place(pthread_mutex_t *handle) { return sos2_load(handle) >= IN_PLACE_WAITED; }

/* Takes an in-place mutex if it was free, marked waited for, so that its
 * unlock wakes whoever else waits. */
static bool take_in_place(pthread_mutex_t *handle) {
    return __atomic_exchange_n(handle, IN_PLACE_WAITED, __ATOMIC_ACQUIRE) == IN_PLACE_FREE;
}

int pthread_mutex_init(pthread_mutex_t *handle, const pthread_mutexattr_t *attr) {
    if (attr && (!attr->is_initialized || attr->type < 0 || attr->type > PTHREAD_MUTEX_DEFAULT))
        return EINVAL;
    int type = attr ? attr->type : PTHREAD_MUTEX_NORMAL;
    if (type == PTHREAD_MUTEX_NORMAL || type == PTHREAD_MUTEX_DEFAULT) {
        sos2_store(handle, IN_PLACE_FREE);
        return 0;
    }
    uint32_t id = allocate_mutex(type);
    if (!id) return EAGAIN;
    sos2_store(handle, id);
    return 0;
}

int pthread_mutex_destroy(pthread_mutex_t *handle) {
    if (in_place(handle)) return sos2_cas(handle, IN_PLACE_FREE, 0) ? 0 : EBUSY;
    uint32_t raw = 0;
    struct mutex *m = mutex_acquire(handle, &raw);
    if (!m) return EINVAL;
    if (!sos2_trylock(&m->lock)) {
        mutex_release(m);
        return EBUSY;
    }
    if (m->lock.depth > 1 || __atomic_load_n(&m->lock.waiters, __ATOMIC_SEQ_CST)) {
        sos2_unlock(&m->lock);
        mutex_release(m);
        return EBUSY;
    }
    if (!sos2_cas(handle, raw, 0)) {
        sos2_unlock(&m->lock);
        mutex_release(m);
        return EINVAL;
    }
    sos2_unlock(&m->lock);
    /* Drop both our temporary reference and the handle's own reference. */
    if (__atomic_sub_fetch(&m->refs, 2, __ATOMIC_ACQ_REL) == 0) sos2_store(&m->used, 0);
    return 0;
}

int pthread_mutex_lock(pthread_mutex_t *handle) {
    if (in_place(handle)) {
        if (!sos2_cas(handle, IN_PLACE_FREE, IN_PLACE_HELD))
            while (!take_in_place(handle))
                sos2_thread_wait(handle, IN_PLACE_WAITED, USER_THREAD_WAIT_FOREVER);
        return 0;
    }
    struct mutex *m = mutex_acquire(handle, NULL);
    if (!m) return EINVAL;
    if (m->type != PTHREAD_MUTEX_RECURSIVE && sos2_load(&m->lock.owner) == self_id()) {
        mutex_release(m);
        return EDEADLK;
    }
    sos2_lock(&m->lock);
    mutex_release(m);
    return 0;
}

int pthread_mutex_trylock(pthread_mutex_t *handle) {
    if (in_place(handle)) return sos2_cas(handle, IN_PLACE_FREE, IN_PLACE_HELD) ? 0 : EBUSY;
    struct mutex *m = mutex_acquire(handle, NULL);
    if (!m) return EINVAL;
    int r = (m->type != PTHREAD_MUTEX_RECURSIVE && sos2_load(&m->lock.owner) == self_id()) ||
                    !sos2_trylock(&m->lock)
                ? EBUSY
                : 0;
    mutex_release(m);
    return r;
}

int pthread_mutex_unlock(pthread_mutex_t *handle) {
    if (in_place(handle)) {
        uint32_t was = __atomic_exchange_n(handle, IN_PLACE_FREE, __ATOMIC_RELEASE);
        if (was == IN_PLACE_WAITED) sos2_thread_wake(handle, 1);
        return was == IN_PLACE_FREE ? EPERM : 0;
    }
    struct mutex *m = mutex_acquire(handle, NULL);
    if (!m) return EINVAL;
    int r = 0;
    if (sos2_load(&m->lock.owner) != self_id()) r = EPERM;
    else sos2_unlock(&m->lock);
    mutex_release(m);
    return r;
}

/* A timed wait's end in microseconds on the clock kind (1 the wall clock,
 * 0 the monotonic one) it is then read on, and in *now that clock's time.
 * Without the wall clock, CLOCK_REALTIME reads the monotonic clock
 * (clock_gettime), so a deadline taken from it is waited out on that clock:
 * one that has passed fails at once, as a caller's loop expects. */
static uint64_t wait_end(const struct timespec *deadline, int *kind, uint64_t *now) {
    if (!*kind || sos2_clock_read(1, now) < 0) {
        *kind = 0;
        *now = sos2_clock(0);
    }
    return sos2_timespec_us(deadline);
}

int pthread_mutex_timedlock(pthread_mutex_t *handle, const struct timespec *deadline) {
    bool place = in_place(handle);
    struct mutex *m = place ? NULL : mutex_acquire(handle, NULL);
    if (!place && !m) return EINVAL;
    if (m && m->type != PTHREAD_MUTEX_RECURSIVE && sos2_load(&m->lock.owner) == self_id()) {
        mutex_release(m);
        return EDEADLK;
    }
    if (place ? sos2_cas(handle, IN_PLACE_FREE, IN_PLACE_HELD) : sos2_trylock(&m->lock)) {
        if (m) mutex_release(m);
        return 0;
    }
    if (!deadline || deadline->tv_sec < 0 || deadline->tv_nsec < 0 ||
        deadline->tv_nsec >= 1000000000) {
        if (m) mutex_release(m);
        return EINVAL;
    }
    int kind = 1;
    uint64_t now, end = wait_end(deadline, &kind, &now);
    int r = 0;
    uint32_t *word = place ? handle : &m->lock.owner;
    if (m) {
        __atomic_add_fetch(&m->lock.waiters, 1, __ATOMIC_ACQ_REL);
        __atomic_thread_fence(__ATOMIC_SEQ_CST); /* as in sos2_lock */
    }
    while (place ? !take_in_place(handle) : !sos2_trylock(&m->lock)) {
        if (now >= end) {
            r = ETIMEDOUT;
            break;
        }
        uint64_t left = end - now;
        uint32_t seen = place ? IN_PLACE_WAITED : sos2_load(word);
        if (seen)
            sos2_thread_wait(word, seen, left >= UINT32_MAX ? UINT32_MAX - 1 : (uint32_t)left);
        int status = sos2_clock_read(kind, &now);
        if (status < 0) {
            r = -status;
            break;
        }
    }
    if (m) {
        __atomic_sub_fetch(&m->lock.waiters, 1, __ATOMIC_ACQ_REL);
        mutex_release(m);
    }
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

static uint32_t allocate_condition(clockid_t clock) {
    for (unsigned i = 0; i < OBJECTS; ++i)
        if (sos2_cas(&conditions[i].used, 0, 1)) {
            uint32_t generation = next_generation(conditions[i].generation);
            conditions[i].clock = clock;
            __atomic_store_n(&conditions[i].sequence, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&conditions[i].waiters, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&conditions[i].generation, generation, __ATOMIC_RELEASE);
            __atomic_store_n(&conditions[i].refs, 1, __ATOMIC_RELEASE);
            return handle_make(i, generation);
        }
    return 0;
}

static void condition_release(struct condition *c) {
    if (__atomic_sub_fetch(&c->refs, 1, __ATOMIC_ACQ_REL) == 0) sos2_store(&c->used, 0);
}

static struct condition *condition_acquire(pthread_cond_t *handle, uint32_t *out_raw) {
    uint32_t raw = sos2_load(handle);
    if (raw == UINT32_MAX) {
        uint32_t fresh = allocate_condition(CLOCK_REALTIME);
        if (!fresh) return NULL;
        if (sos2_cas(handle, UINT32_MAX, fresh)) raw = fresh;
        else {
            condition_release(&conditions[handle_index(fresh) - 1]);
            raw = sos2_load(handle);
        }
    }
    unsigned index = handle_index(raw);
    uint32_t generation = handle_generation(raw);
    if (!index || index > OBJECTS || !generation || generation > HANDLE_GEN_MAX) return NULL;
    struct condition *c = &conditions[index - 1];
    uint32_t refs = __atomic_load_n(&c->refs, __ATOMIC_ACQUIRE);
    while (refs) {
        if (__atomic_compare_exchange_n(&c->refs, &refs, refs + 1, 0, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            if (__atomic_load_n(&c->generation, __ATOMIC_ACQUIRE) != generation) {
                condition_release(c);
                return NULL;
            }
            if (out_raw) *out_raw = raw;
            return c;
        }
    }
    return NULL;
}

int pthread_cond_init(pthread_cond_t *handle, const pthread_condattr_t *attr) {
    uint32_t id = allocate_condition(attr ? attr->clock : CLOCK_REALTIME);
    if (!id) return EAGAIN;
    sos2_store(handle, id);
    return 0;
}

int pthread_cond_destroy(pthread_cond_t *handle) {
    if (sos2_load(handle) == UINT32_MAX) {
        if (sos2_cas(handle, UINT32_MAX, 0)) return 0;
    }
    uint32_t raw = 0;
    struct condition *c = condition_acquire(handle, &raw);
    if (!c) return EINVAL;
    if (__atomic_load_n(&c->waiters, __ATOMIC_SEQ_CST)) {
        condition_release(c);
        return EBUSY;
    }
    if (!sos2_cas(handle, raw, 0)) {
        condition_release(c);
        return EINVAL;
    }
    /* Drop both our reference and the handle's own; an in-flight notify releases the slot. */
    if (__atomic_sub_fetch(&c->refs, 2, __ATOMIC_ACQ_REL) == 0) sos2_store(&c->used, 0);
    return 0;
}

static int notify(pthread_cond_t *handle, unsigned count) {
    struct condition *c = condition_acquire(handle, NULL);
    if (!c) return EINVAL;
    __atomic_add_fetch(&c->sequence, 1, __ATOMIC_RELEASE);
    sos2_thread_wake(&c->sequence, count);
    condition_release(c);
    return 0;
}

int pthread_cond_signal(pthread_cond_t *c) { return notify(c, 1); }

int pthread_cond_broadcast(pthread_cond_t *c) { return notify(c, UINT32_MAX); }

static int wait_condition(pthread_cond_t *handle, pthread_mutex_t *m, bool use_cond_clock,
                          clockid_t clock, const struct timespec *deadline) {
    struct condition *c = condition_acquire(handle, NULL);
    if (!c) return EINVAL;
    if (use_cond_clock) clock = c->clock;
    uint64_t end = 0, now = 0;
    int kind = clock == CLOCK_REALTIME;
    if (deadline) {
        if ((clock != CLOCK_MONOTONIC && clock != CLOCK_REALTIME) || deadline->tv_sec < 0 ||
            deadline->tv_nsec < 0 || deadline->tv_nsec >= 1000000000) {
            condition_release(c);
            return EINVAL;
        }
        end = wait_end(deadline, &kind, &now);
    }
    __atomic_add_fetch(&c->waiters, 1, __ATOMIC_SEQ_CST);
    unsigned sequence = sos2_load(&c->sequence);
    int r = pthread_mutex_unlock(m);
    if (r) {
        __atomic_sub_fetch(&c->waiters, 1, __ATOMIC_ACQ_REL);
        condition_release(c);
        return r;
    }
    while (sos2_load(&c->sequence) == sequence) {
        unsigned us = USER_THREAD_WAIT_FOREVER;
        if (deadline) {
            if (now >= end) {
                r = ETIMEDOUT;
                break;
            }
            uint64_t left = end - now;
            us = left >= UINT32_MAX ? UINT32_MAX - 1 : left;
        }
        int status = sos2_thread_wait(&c->sequence, sequence, us);
        if (status == -ETIMEDOUT && deadline) {
            int clock_status = sos2_clock_read(kind, &now);
            if (clock_status < 0) {
                r = -clock_status;
                break;
            }
            continue;
        }
        r = status == -EAGAIN ? 0 : -status;
        break;
    }
    __atomic_sub_fetch(&c->waiters, 1, __ATOMIC_ACQ_REL);
    condition_release(c);
    int locked = pthread_mutex_lock(m);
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
    uint32_t used, refs, generation, state, waiters;
} rwlocks[OBJECTS];

static uint32_t allocate_rwlock(void) {
    for (unsigned i = 0; i < OBJECTS; ++i)
        if (sos2_cas(&rwlocks[i].used, 0, 1)) {
            uint32_t generation = next_generation(rwlocks[i].generation);
            __atomic_store_n(&rwlocks[i].state, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&rwlocks[i].waiters, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&rwlocks[i].generation, generation, __ATOMIC_RELEASE);
            __atomic_store_n(&rwlocks[i].refs, 1, __ATOMIC_RELEASE);
            return handle_make(i, generation);
        }
    return 0;
}

static void rwlock_put(struct rwlock *l) {
    if (__atomic_sub_fetch(&l->refs, 1, __ATOMIC_ACQ_REL) == 0) sos2_store(&l->used, 0);
}

static struct rwlock *rwlock_get(pthread_rwlock_t *handle, uint32_t *out_raw) {
    uint32_t raw = sos2_load(handle);
    if (raw == UINT32_MAX) {
        uint32_t fresh = allocate_rwlock();
        if (!fresh) return NULL;
        if (sos2_cas(handle, UINT32_MAX, fresh)) raw = fresh;
        else {
            rwlock_put(&rwlocks[handle_index(fresh) - 1]);
            raw = sos2_load(handle);
        }
    }
    unsigned index = handle_index(raw);
    uint32_t generation = handle_generation(raw);
    if (!index || index > OBJECTS || !generation || generation > HANDLE_GEN_MAX) return NULL;
    struct rwlock *l = &rwlocks[index - 1];
    uint32_t refs = __atomic_load_n(&l->refs, __ATOMIC_ACQUIRE);
    while (refs) {
        if (__atomic_compare_exchange_n(&l->refs, &refs, refs + 1, 0, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            if (__atomic_load_n(&l->generation, __ATOMIC_ACQUIRE) != generation) {
                rwlock_put(l);
                return NULL;
            }
            if (out_raw) *out_raw = raw;
            return l;
        }
    }
    return NULL;
}

int pthread_rwlock_init(pthread_rwlock_t *handle, const pthread_rwlockattr_t *attr) {
    (void)attr;
    uint32_t id = allocate_rwlock();
    if (!id) return EAGAIN;
    sos2_store(handle, id);
    return 0;
}

int pthread_rwlock_destroy(pthread_rwlock_t *handle) {
    if (sos2_load(handle) == UINT32_MAX) {
        if (sos2_cas(handle, UINT32_MAX, 0)) return 0;
    }
    uint32_t raw = 0;
    struct rwlock *l = rwlock_get(handle, &raw);
    if (!l) return EINVAL;
    if (!sos2_cas(&l->state, 0, RWLOCK_WRITER)) {
        rwlock_put(l);
        return EBUSY;
    }
    if (__atomic_load_n(&l->waiters, __ATOMIC_SEQ_CST)) {
        __atomic_store_n(&l->state, 0, __ATOMIC_SEQ_CST);
        sos2_thread_wake(&l->state, UINT32_MAX);
        rwlock_put(l);
        return EBUSY;
    }
    if (!sos2_cas(handle, raw, 0)) {
        __atomic_store_n(&l->state, 0, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&l->waiters, __ATOMIC_SEQ_CST))
            sos2_thread_wake(&l->state, UINT32_MAX);
        rwlock_put(l);
        return EINVAL;
    }
    __atomic_store_n(&l->state, 0, __ATOMIC_RELEASE);
    if (__atomic_sub_fetch(&l->refs, 2, __ATOMIC_ACQ_REL) == 0) sos2_store(&l->used, 0);
    return 0;
}

static int rwlock_acquire(pthread_rwlock_t *handle, bool write, bool wait) {
    struct rwlock *l = rwlock_get(handle, NULL);
    if (!l) return EINVAL;
    for (;;) {
        uint32_t state = sos2_load(&l->state);
        if (!write && state == RWLOCK_WRITER - 1) {
            rwlock_put(l);
            return EAGAIN;
        }
        if (write ? !state : !(state & RWLOCK_WRITER)) {
            if (sos2_cas(&l->state, state, write ? RWLOCK_WRITER : state + 1)) {
                rwlock_put(l);
                return 0;
            }
            continue;
        }
        if (!wait) {
            rwlock_put(l);
            return EBUSY;
        }
        __atomic_add_fetch(&l->waiters, 1, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&l->state, __ATOMIC_SEQ_CST) == state)
            sos2_thread_wait(&l->state, state, USER_THREAD_WAIT_FOREVER);
        __atomic_sub_fetch(&l->waiters, 1, __ATOMIC_ACQ_REL);
    }
}

int pthread_rwlock_rdlock(pthread_rwlock_t *l) { return rwlock_acquire(l, false, true); }

int pthread_rwlock_tryrdlock(pthread_rwlock_t *l) { return rwlock_acquire(l, false, false); }

int pthread_rwlock_wrlock(pthread_rwlock_t *l) { return rwlock_acquire(l, true, true); }

int pthread_rwlock_trywrlock(pthread_rwlock_t *l) { return rwlock_acquire(l, true, false); }

int pthread_rwlock_unlock(pthread_rwlock_t *handle) {
    struct rwlock *l = rwlock_get(handle, NULL);
    if (!l) return EINVAL;
    uint32_t state = __atomic_load_n(&l->state, __ATOMIC_ACQUIRE);
    for (;;) {
        if (!state) {
            rwlock_put(l);
            return EPERM;
        }
        uint32_t next = state == RWLOCK_WRITER ? 0 : state - 1;
        if (__atomic_compare_exchange_n(&l->state, &state, next, 0, __ATOMIC_SEQ_CST,
                                        __ATOMIC_ACQUIRE))
            break;
    }
    if (__atomic_load_n(&l->waiters, __ATOMIC_SEQ_CST)) sos2_thread_wake(&l->state, UINT32_MAX);
    rwlock_put(l);
    return 0;
}

int pthread_rwlockattr_init(pthread_rwlockattr_t *a) {
    memset(a, 0, sizeof(*a));
    a->is_initialized = 1;
    return 0;
}

int pthread_rwlockattr_destroy(pthread_rwlockattr_t *a) {
    a->is_initialized = 0;
    return 0;
}

/* Barriers: the last thread to arrive resets the count, then advances the
 * generation that the others sleep on. */
#define BARRIERS 64

static struct barrier {
    uint32_t used, refs, slot_generation, count, arrived, generation;
    struct sos2_lock lock;
} barriers[BARRIERS];

static void barrier_release(struct barrier *b) {
    if (__atomic_sub_fetch(&b->refs, 1, __ATOMIC_ACQ_REL) == 0) sos2_store(&b->used, 0);
}

static struct barrier *barrier_acquire(pthread_barrier_t *handle, uint32_t *out_raw) {
    uint32_t raw = sos2_load(handle);
    unsigned index = handle_index(raw);
    uint32_t generation = handle_generation(raw);
    if (!index || index > BARRIERS || !generation || generation > HANDLE_GEN_MAX) return NULL;
    struct barrier *b = &barriers[index - 1];
    uint32_t refs = __atomic_load_n(&b->refs, __ATOMIC_ACQUIRE);
    while (refs) {
        if (__atomic_compare_exchange_n(&b->refs, &refs, refs + 1, 0, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            if (__atomic_load_n(&b->slot_generation, __ATOMIC_ACQUIRE) != generation) {
                barrier_release(b);
                return NULL;
            }
            if (out_raw) *out_raw = raw;
            return b;
        }
    }
    return NULL;
}

int pthread_barrier_init(pthread_barrier_t *handle, const pthread_barrierattr_t *attr,
                         unsigned count) {
    (void)attr;
    if (!count) return EINVAL;
    for (unsigned i = 0; i < BARRIERS; ++i)
        if (sos2_cas(&barriers[i].used, 0, 1)) {
            uint32_t generation = next_generation(barriers[i].slot_generation);
            barriers[i].count = count;
            /* The round generation carries on across reuse. */
            sos2_store(&barriers[i].arrived, 0);
            __atomic_store_n(&barriers[i].slot_generation, generation, __ATOMIC_RELEASE);
            __atomic_store_n(&barriers[i].refs, 1, __ATOMIC_RELEASE);
            sos2_store(handle, handle_make(i, generation));
            return 0;
        }
    return EAGAIN;
}

int pthread_barrier_destroy(pthread_barrier_t *handle) {
    uint32_t raw = 0;
    struct barrier *b = barrier_acquire(handle, &raw);
    if (!b) return EINVAL;
    sos2_lock(&b->lock);
    if (b->arrived) {
        sos2_unlock(&b->lock);
        barrier_release(b);
        return EBUSY;
    }
    if (!sos2_cas(handle, raw, 0)) {
        sos2_unlock(&b->lock);
        barrier_release(b);
        return EINVAL;
    }
    sos2_unlock(&b->lock);
    if (__atomic_sub_fetch(&b->refs, 2, __ATOMIC_ACQ_REL) == 0) sos2_store(&b->used, 0);
    return 0;
}

int pthread_barrier_wait(pthread_barrier_t *handle) {
    struct barrier *b = barrier_acquire(handle, NULL);
    if (!b) return EINVAL;
    /* An arrival must join the generation it sampled. With more callers
     * than participants, the next round can start before anyone wakes. */
    sos2_lock(&b->lock);
    uint32_t generation = sos2_load(&b->generation);
    if (++b->arrived == b->count) {
        b->arrived = 0;
        sos2_store(&b->generation, generation + 1);
        sos2_unlock(&b->lock);
        sos2_thread_wake(&b->generation, UINT32_MAX);
        barrier_release(b);
        return PTHREAD_BARRIER_SERIAL_THREAD;
    }
    sos2_unlock(&b->lock);
    while (sos2_load(&b->generation) == generation)
        sos2_thread_wait(&b->generation, generation, USER_THREAD_WAIT_FOREVER);
    barrier_release(b);
    return 0;
}

int pthread_barrierattr_init(pthread_barrierattr_t *a) {
    memset(a, 0, sizeof(*a));
    a->is_initialized = 1;
    return 0;
}

int pthread_barrierattr_destroy(pthread_barrierattr_t *a) {
    a->is_initialized = 0;
    return 0;
}
