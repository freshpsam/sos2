#include "internal.h"
#include <semaphore.h>
#include <errno.h>
#include <string.h>

#define SEM_WAITED 0x80000000u
_Static_assert(sizeof(unsigned) == sizeof(uint32_t), "sem_t count matches futex word");
_Static_assert((unsigned)SEM_VALUE_MAX < SEM_WAITED, "SEM_WAITED bit must stay outside count");

static int result(int error) {
    if (error) {
        errno = error;
        return -1;
    }
    return 0;
}

int sem_init(sem_t *sem, int shared, unsigned value) {
    if (shared) return result(ENOSYS);
    if (!sem || value > (unsigned)SEM_VALUE_MAX) return result(EINVAL);
    memset(sem, 0, sizeof(*sem));
    __atomic_store_n(&sem->value, value, __ATOMIC_RELAXED);
    __atomic_store_n(&sem->waiters, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&sem->initialized, 1, __ATOMIC_RELEASE);
    return 0;
}

int sem_destroy(sem_t *sem) {
    if (!sem || !__atomic_load_n(&sem->initialized, __ATOMIC_ACQUIRE)) return result(EINVAL);
    if (__atomic_load_n(&sem->waiters, __ATOMIC_SEQ_CST)) return result(EBUSY);
    unsigned expected = 1;
    if (!__atomic_compare_exchange_n(&sem->initialized, &expected, 0, 0, __ATOMIC_SEQ_CST,
                                     __ATOMIC_RELAXED))
        return result(EINVAL);
    return 0;
}

int sem_post(sem_t *sem) {
    if (!sem || !__atomic_load_n(&sem->initialized, __ATOMIC_ACQUIRE)) return result(EINVAL);
    unsigned value = __atomic_load_n(&sem->value, __ATOMIC_RELAXED);
    for (;;) {
        unsigned count = value & ~SEM_WAITED;
        if (count >= (unsigned)SEM_VALUE_MAX) return result(EOVERFLOW);
        /* Clear SEM_WAITED in the release CAS so *sem is never dereferenced afterward. */
        if (__atomic_compare_exchange_n(&sem->value, &value, count + 1, 0, __ATOMIC_RELEASE,
                                        __ATOMIC_RELAXED))
            break;
    }
    if (value & SEM_WAITED) sos2_thread_wake((uint32_t *)&sem->value, UINT32_MAX);
    return 0;
}

static int try_take(sem_t *sem) {
    unsigned value = __atomic_load_n(&sem->value, __ATOMIC_RELAXED);
    for (;;) {
        unsigned count = value & ~SEM_WAITED;
        if (!count) return 0;
        if (__atomic_compare_exchange_n(&sem->value, &value, value - 1, 0, __ATOMIC_ACQUIRE,
                                        __ATOMIC_RELAXED))
            return 1;
    }
}

static int wait_for(sem_t *sem, int immediate, const struct timespec *deadline) {
    if (!sem || !__atomic_load_n(&sem->initialized, __ATOMIC_ACQUIRE)) return result(EINVAL);
    if (deadline &&
        (deadline->tv_sec < 0 || deadline->tv_nsec < 0 || deadline->tv_nsec >= 1000000000))
        return result(EINVAL);
    if (try_take(sem)) return 0;
    if (immediate) return result(EAGAIN);

    int kind = 1;
    uint64_t now = 0, end = 0;
    if (deadline) {
        if (sos2_clock_read(1, &now) < 0) {
            kind = 0;
            now = sos2_clock(0);
        }
        end = sos2_timespec_us(deadline);
    }

    int error = 0;
    __atomic_add_fetch(&sem->waiters, 1, __ATOMIC_ACQ_REL);
    for (;;) {
        if (try_take(sem)) break;
        uint32_t us = USER_THREAD_WAIT_FOREVER;
        if (deadline) {
            if (now >= end) {
                error = ETIMEDOUT;
                break;
            }
            uint64_t left = end - now;
            us = left >= UINT32_MAX ? UINT32_MAX - 1 : (uint32_t)left;
        }
        unsigned expected = 0;
        if (!__atomic_compare_exchange_n(&sem->value, &expected, SEM_WAITED, 0, __ATOMIC_ACQ_REL,
                                         __ATOMIC_RELAXED) &&
            expected != SEM_WAITED)
            continue;
        int status = sos2_thread_wait((uint32_t *)&sem->value, SEM_WAITED, us);
        if (status < 0 && status != -EAGAIN && status != -ETIMEDOUT) {
            error = -status;
            break;
        }
        if (deadline) {
            int clock_status = sos2_clock_read(kind, &now);
            if (clock_status < 0) {
                error = -clock_status;
                break;
            }
        }
    }
    __atomic_sub_fetch(&sem->waiters, 1, __ATOMIC_ACQ_REL);
    return result(error);
}

int sem_wait(sem_t *sem) { return wait_for(sem, 0, NULL); }

int sem_trywait(sem_t *sem) { return wait_for(sem, 1, NULL); }

int sem_timedwait(sem_t *sem, const struct timespec *deadline) {
    if (!deadline) return result(EINVAL);
    return wait_for(sem, 0, deadline);
}

int sem_getvalue(sem_t *sem, int *value) {
    if (!sem || !__atomic_load_n(&sem->initialized, __ATOMIC_ACQUIRE) || !value)
        return result(EINVAL);
    *value = (int)(__atomic_load_n(&sem->value, __ATOMIC_ACQUIRE) & ~SEM_WAITED);
    return 0;
}
