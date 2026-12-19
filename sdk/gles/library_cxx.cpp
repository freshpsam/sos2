// The C++ runtime pieces the GL library defines itself (library.c says why):
// Mesa is built without exceptions, so allocation failures and the
// standard library's errors end the process, and nothing unwinds through
// the library. Memory is the program's, through malloc and free.
#include <cstddef>
#include <cstdlib>
#include <new>
#include <pthread.h>

void *operator new(std::size_t size) {
    void *pointer = std::malloc(size ? size : 1);
    if (!pointer) std::abort();
    return pointer;
}

void *operator new[](std::size_t size) { return operator new(size); }

void *operator new(std::size_t size, const std::nothrow_t &) noexcept {
    return std::malloc(size ? size : 1);
}

void *operator new[](std::size_t size, const std::nothrow_t &) noexcept {
    return std::malloc(size ? size : 1);
}

void operator delete(void *pointer) noexcept { std::free(pointer); }

void operator delete[](void *pointer) noexcept { std::free(pointer); }

void operator delete(void *pointer, std::size_t) noexcept { std::free(pointer); }

void operator delete[](void *pointer, std::size_t) noexcept { std::free(pointer); }

void operator delete(void *pointer, const std::nothrow_t &) noexcept { std::free(pointer); }

void operator delete[](void *pointer, const std::nothrow_t &) noexcept { std::free(pointer); }

namespace std {
void __throw_bad_alloc() { abort(); }

void __throw_bad_array_new_length() { abort(); }

void __throw_length_error(const char *) { abort(); }

void __throw_logic_error(const char *) { abort(); }

void __throw_out_of_range(const char *) { abort(); }

void __throw_out_of_range_fmt(const char *, ...) { abort(); }

void __throw_invalid_argument(const char *) { abort(); }

void __throw_system_error(int) { abort(); }

void __throw_bad_function_call() { abort(); }
} // namespace std

extern "C" {
void __cxa_pure_virtual() { abort(); }

void __cxa_throw_bad_array_new_length() { abort(); }

// Guards for function-local statics: one process-wide lock (the program's
// pthread mutex) serializes their first construction. It is recursive, as a
// thread that holds it may meet another guard while constructing (one
// static's constructor using another). The guard's first byte (the ARM
// EABI's lowest bit) says it is done.
static pthread_mutex_t guard_lock;

// Made before the library's constructors (library.c's start).
void sos2_library_guards() {
    pthread_mutexattr_t attributes;
    pthread_mutexattr_init(&attributes);
    pthread_mutexattr_settype(&attributes, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&guard_lock, &attributes);
    pthread_mutexattr_destroy(&attributes);
}

#ifdef __arm__
typedef int guard_t;

static inline bool guard_done(guard_t *guard) {
    return __atomic_load_n(guard, __ATOMIC_ACQUIRE) & 1;
}

static inline bool guard_active(guard_t *guard) {
    return __atomic_load_n(guard, __ATOMIC_RELAXED) & 2;
}

static inline void guard_begin(guard_t *guard) { __atomic_store_n(guard, 2, __ATOMIC_RELAXED); }

static inline void guard_clear(guard_t *guard) { __atomic_store_n(guard, 0, __ATOMIC_RELAXED); }

static inline void guard_set(guard_t *guard) { __atomic_store_n(guard, 1, __ATOMIC_RELEASE); }
#else
typedef long long guard_t;

static inline bool guard_done(guard_t *guard) {
    return __atomic_load_n((unsigned char *)guard, __ATOMIC_ACQUIRE) != 0;
}

static inline bool guard_active(guard_t *guard) {
    return __atomic_load_n(((unsigned char *)guard) + 1, __ATOMIC_RELAXED) != 0;
}

static inline void guard_begin(guard_t *guard) {
    __atomic_store_n(((unsigned char *)guard) + 1, 1, __ATOMIC_RELAXED);
}

static inline void guard_clear(guard_t *guard) {
    __atomic_store_n(((unsigned char *)guard) + 1, 0, __ATOMIC_RELAXED);
}

static inline void guard_set(guard_t *guard) {
    __atomic_store_n(((unsigned char *)guard) + 1, 0, __ATOMIC_RELAXED);
    __atomic_store_n((unsigned char *)guard, 1, __ATOMIC_RELEASE);
}
#endif

int __cxa_guard_acquire(guard_t *guard) {
    if (guard_done(guard)) return 0;
    pthread_mutex_lock(&guard_lock);
    if (guard_done(guard)) {
        pthread_mutex_unlock(&guard_lock);
        return 0;
    }
    if (guard_active(guard)) std::abort();
    guard_begin(guard);
    return 1; // held until release or abort
}

void __cxa_guard_release(guard_t *guard) {
    guard_set(guard);
    pthread_mutex_unlock(&guard_lock);
}

void __cxa_guard_abort(guard_t *guard) {
    guard_clear(guard);
    pthread_mutex_unlock(&guard_lock);
}
}
