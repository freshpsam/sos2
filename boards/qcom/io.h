#ifndef SOS2_QCOM_IO_H
#define SOS2_QCOM_IO_H
#include "platform.h"

/* A device register, ordered against the accesses around it. */
static inline uint32_t read32(uintptr_t address) {
    uint32_t value = mmio_read32(address);
    barrier();
    return value;
}

static inline void write32(uintptr_t address, uint32_t value) {
    barrier();
    mmio_write32(address, value);
    barrier();
}

/* A word of the memory shared with another processor, uncached, read before
 * what follows it and written after what precedes it. */
static inline uint32_t shared_get(const volatile unsigned char *p) {
    uint32_t value = *(const volatile uint32_t *)p;
    barrier();
    return value;
}

static inline void shared_put(volatile unsigned char *p, uint32_t value) {
    barrier();
    *(volatile uint32_t *)p = value;
}

/* The masked bits set to value, the others kept. */
static inline void update32(uintptr_t address, uint32_t mask, uint32_t value) {
    write32(address, (read32(address) & ~mask) | value);
}

/* The same: whether they then read back so. */
static inline bool set_bits(uintptr_t address, uint32_t mask, uint32_t value) {
    update32(address, mask, value);
    return (read32(address) & mask) == value;
}

/* Until the masked bits read value: false once limit microseconds passed. */
static inline bool wait_bits(uintptr_t address, uint32_t mask, uint32_t value, uint32_t limit) {
    uint64_t start = time_us();
    while ((read32(address) & mask) != value)
        if (time_us() - start >= limit) return false;
    return true;
}
#endif
