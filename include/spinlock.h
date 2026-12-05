#ifndef SOS2_SPINLOCK_H
#define SOS2_SPINLOCK_H
#include <stdbool.h>
#include <stdint.h>

/* The kernel's lock between CPUs: for the state a CPU changes for the thread
 * it runs (kernel/protection/process.c), whichever CPU that is. Kernel code
 * runs with interrupts masked and never sleeps, so a holder always runs on;
 * hold one for microseconds, never across kernel_io_wait, and take them in
 * one order: the scheduler's, then a process's memory, then an address
 * space's, then the page pool's.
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

static inline void spin_lock(struct spinlock *lock) {
    if (!spinlocks_live) return;
#if defined(__aarch64__)
    uint32_t value, failed;
    __asm__ volatile("1: ldaxr %w0, [%2]\n"
                     "cbnz %w0, 2f\n"
                     "stxr %w1, %w3, [%2]\n"
                     "cbz %w1, 3f\n"
                     "b 1b\n"
                     "2: yield\n"
                     "b 1b\n"
                     "3:"
                     : "=&r"(value), "=&r"(failed)
                     : "r"(&lock->held), "r"(1)
                     : "memory");
#elif defined(__arm__)
    uint32_t value;
    __asm__ volatile("1: ldrex %0, [%1]\n"
                     "cmp %0, #0\n"
                     "strexeq %0, %2, [%1]\n"
                     "cmpeq %0, #0\n"
                     "bne 1b\n"
                     "dmb ish"
                     : "=&r"(value)
                     : "r"(&lock->held), "r"(1)
                     : "cc", "memory");
#else
    while (__atomic_exchange_n(&lock->held, 1, __ATOMIC_ACQUIRE))
        while (__atomic_load_n(&lock->held, __ATOMIC_RELAXED)) __asm__ volatile("pause");
#endif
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
