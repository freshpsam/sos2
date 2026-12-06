#ifndef SOS2_SPINLOCK_H
#define SOS2_SPINLOCK_H
#include <stdbool.h>
#include <stdint.h>

/* The kernel's lock between CPUs: for the state a CPU changes for the thread
 * it runs (kernel/protection/process.c), whichever CPU that is. Kernel code
 * runs with interrupts masked and never sleeps, so a holder always runs on;
 * hold one for microseconds, never across kernel_io_wait, and take them in
 * one order: the scheduler's, then a process's memory, then an address
 * space's, then the page pool's. A CPU that fails while it holds one never
 * lets go: CPU 0, waiting for it, stops the system instead (spin_lock_slow).
 * On ARM a lock's word must lie in cached memory: exclusive instructions
 * are not guaranteed to work on the non-cacheable memory that holds the rest
 * of the kernel's data, nor before translation is on. So a static lock is
 * defined with SPINLOCK_DATA, others lie in vm_cpu_alloc's pages, and locks
 * do nothing until spinlocks_enable, which smp_init calls once a second CPU
 * runs; a kernel on one CPU never needs them. */
struct spinlock {
    uint32_t held;
};

#define SPINLOCK_DATA __attribute__((section(".cpu_private")))

extern bool spinlocks_live;
void spinlocks_enable(void);
/* Waits for a lock that spin_try found held (kernel/platform.c). */
void spin_lock_slow(struct spinlock *lock);

/* One attempt: whether the lock is now this CPU's. */
static inline bool spin_try(struct spinlock *lock) {
#if defined(__aarch64__)
    uint32_t value, failed = 1;
    __asm__ volatile("ldaxr %w0, [%2]\n"
                     "cbnz %w0, 1f\n"
                     "stxr %w1, %w3, [%2]\n"
                     "1:"
                     : "=&r"(value), "+&r"(failed)
                     : "r"(&lock->held), "r"(1)
                     : "memory");
    return !failed;
#elif defined(__arm__)
    uint32_t value;
    __asm__ volatile("ldrex %0, [%1]\n"
                     "cmp %0, #0\n"
                     "strexeq %0, %2, [%1]"
                     : "=&r"(value)
                     : "r"(&lock->held), "r"(1)
                     : "cc", "memory");
    if (value) return false;
    __asm__ volatile("dmb ish" ::: "memory");
    return true;
#else
    return !__atomic_exchange_n(&lock->held, 1, __ATOMIC_ACQUIRE);
#endif
}

static inline void spin_lock(struct spinlock *lock) {
    if (!spinlocks_live) return;
    if (!spin_try(lock)) spin_lock_slow(lock);
}

static inline void spin_unlock(struct spinlock *lock) {
    if (!spinlocks_live) return;
#if defined(__aarch64__)
    __asm__ volatile("stlr wzr, [%0]" : : "r"(&lock->held) : "memory");
#elif defined(__arm__)
    __asm__ volatile("dmb ish\n str %1, [%0]\n dmb ish" : : "r"(&lock->held), "r"(0) : "memory");
#else
    __atomic_store_n(&lock->held, 0, __ATOMIC_RELEASE);
#endif
}
#endif
