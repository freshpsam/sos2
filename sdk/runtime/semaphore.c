#include "internal.h"
#include <semaphore.h>
#include <errno.h>
#include <stdbool.h>
#include <string.h>

#define SEM_WAITED 0x80000000u
_Static_assert(sizeof(unsigned) == sizeof(uint32_t), "sem_t count matches futex word");
_Static_assert((unsigned)SEM_VALUE_MAX < SEM_WAITED, "SEM_WAITED bit must stay outside count");

int sem_init(sem_t *sem, int shared, unsigned value) {
    if (shared) return sos2_result(-ENOSYS);
    if (!sem || value > (unsigned)SEM_VALUE_MAX) return sos2_result(-EINVAL);
    memset(sem, 0, sizeof(*sem));
    __atomic_store_n(&sem->value, value, __ATOMIC_RELAXED);
    __atomic_store_n(&sem->waiters, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&sem->initialized, 1, __ATOMIC_RELEASE);
    return 0;
}

int sem_destroy(sem_t *sem) {
    if (!sem || !__atomic_load_n(&sem->initialized, __ATOMIC_ACQUIRE)) return sos2_result(-EINVAL);
    if (__atomic_load_n(&sem->waiters, __ATOMIC_SEQ_CST)) return sos2_result(-EBUSY);
    unsigned expected = 1;
    if (!__atomic_compare_exchange_n(&sem->initialized, &expected, 0, 0, __ATOMIC_SEQ_CST,
                                     __ATOMIC_RELAXED))
        return sos2_result(-EINVAL);
    return 0;
}

int sem_post(sem_t *sem) {
    if (!sem || !__atomic_load_n(&sem->initialized, __ATOMIC_ACQUIRE)) return sos2_result(-EINVAL);
    unsigned value = __atomic_load_n(&sem->value, __ATOMIC_RELAXED);
    for (;;) {
        unsigned count = value & ~SEM_WAITED;
        if (count >= (unsigned)SEM_VALUE_MAX) return sos2_result(-EOVERFLOW);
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

/* Takes the semaphore by the deadline, or without one at once or for good. */
static int wait_for(sem_t *sem, bool immediate, const struct timespec *deadline) {
    if (!sem || !__atomic_load_n(&sem->initialized, __ATOMIC_ACQUIRE)) return sos2_result(-EINVAL);
    if (try_take(sem)) return 0;
    if (immediate) return sos2_result(-EAGAIN);
    struct sos2_deadline end;
    int error = deadline ? sos2_deadline_start(&end, CLOCK_REALTIME, deadline) : 0;
    __atomic_add_fetch(&sem->waiters, 1, __ATOMIC_ACQ_REL);
    while (!error && !try_take(sem)) {
        unsigned expected = 0;
        if (__atomic_compare_exchange_n(&sem->value, &expected, SEM_WAITED, 0, __ATOMIC_ACQ_REL,
                                        __ATOMIC_RELAXED) ||
            expected == SEM_WAITED)
            error = sos2_deadline_wait(deadline ? &end : NULL, (uint32_t *)&sem->value, SEM_WAITED);
    }
    __atomic_sub_fetch(&sem->waiters, 1, __ATOMIC_ACQ_REL);
    return sos2_result(-error);
}

int sem_wait(sem_t *sem) { return wait_for(sem, false, NULL); }

int sem_trywait(sem_t *sem) { return wait_for(sem, true, NULL); }

int sem_timedwait(sem_t *sem, const struct timespec *deadline) {
    if (!deadline) return sos2_result(-EINVAL);
    return wait_for(sem, false, deadline);
}

int sem_getvalue(sem_t *sem, int *value) {
    if (!sem || !__atomic_load_n(&sem->initialized, __ATOMIC_ACQUIRE) || !value)
        return sos2_result(-EINVAL);
    *value = (int)(__atomic_load_n(&sem->value, __ATOMIC_ACQUIRE) & ~SEM_WAITED);
    return 0;
}
