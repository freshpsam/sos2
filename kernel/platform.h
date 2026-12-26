#ifndef SOS2_PLATFORM_H
#define SOS2_PLATFORM_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "arch/cpu.h"

/* Data that ARM caches, whose other kernel data is uncached: what only CPUs
 * use, never a device (arch/kernel.ld). */
#define CPU_PRIVATE __attribute__((section(".cpu_private")))

#ifdef __aarch64__
/* One load or store of one register from a plain base register ("Q"), as a
 * hypervisor can emulate it. In loops GCC otherwise picks post-indexed forms,
 * whose data aborts carry no syndrome (ESR ISV=0): QEMU's HVF stops on them. */
#define MMIO_ACCESSORS(bits, type, suffix)                                          \
    static inline type mmio_read##bits(uintptr_t p) {                              \
        uint32_t v;                                                                \
        __asm__ volatile("ldr" suffix " %w0, %1"                                   \
                         : "=r"(v)                                                 \
                         : "Q"(*(const volatile type *)p)                          \
                         : "memory");                                              \
        return (type)v;                                                            \
    }                                                                              \
    static inline void mmio_write##bits(uintptr_t p, type v) {                     \
        __asm__ volatile("str" suffix " %w1, %0"                                   \
                         : "=Q"(*(volatile type *)p)                               \
                         : "rZ"((uint32_t)v)                                       \
                         : "memory");                                              \
    }
MMIO_ACCESSORS(32, uint32_t, "")
MMIO_ACCESSORS(16, uint16_t, "h")
MMIO_ACCESSORS(8, uint8_t, "b")
#undef MMIO_ACCESSORS
#else
static inline uint32_t mmio_read32(uintptr_t p) { return *(volatile uint32_t *)p; }

static inline void mmio_write32(uintptr_t p, uint32_t v) { *(volatile uint32_t *)p = v; }

static inline uint16_t mmio_read16(uintptr_t p) { return *(volatile uint16_t *)p; }

static inline void mmio_write16(uintptr_t p, uint16_t v) { *(volatile uint16_t *)p = v; }

static inline uint8_t mmio_read8(uintptr_t p) { return *(volatile uint8_t *)p; }

static inline void mmio_write8(uintptr_t p, uint8_t v) { *(volatile uint8_t *)p = v; }
#endif
struct framebuffer;
void platform_set_framebuffer(struct framebuffer *fb);
uint64_t time_us(void);
/* time_us() as this turn of CPU 0's main loop began (kernel/main.c), so that
 * the loop's periodic checks share one reading of the timer, which takes
 * 0.3 us on the Nexus 5. At most a turn old: for comparing with deadlines in
 * the loop, never for measuring time, nor on other CPUs. Before the loop
 * starts, time_us(). */
uint64_t loop_time_us(void);
void loop_time_update(void);
/* Spins for at least us microseconds. */
void delay_us(uint64_t us);
/* Whether condition, asked over and over, comes true within us microseconds. */
#define wait_until(condition, us)                                   \
    ({                                                              \
        uint64_t deadline_ = time_us() + (us);                      \
        bool met_;                                                  \
        while (!(met_ = (condition)) && time_us() <= deadline_) { } \
        met_;                                                       \
    })
/* A PSCI or SiP call into the firmware with arguments a and b (and 0 after
 * them), through HVC for CPU_BOOT_HVC (kernel/boot/devices.h), else SMC: in
 * arch/arm32/psci.S and arch/arm64/psci.S. */
int32_t arm_psci_call(unsigned method, uint32_t function, uintptr_t a, uintptr_t b);
_Noreturn void panic(const char *message);
void *memset(void *dst, int value, size_t n);
void *memcpy(void *dst, const void *src, size_t n);
void *memmove(void *dst, const void *src, size_t n);
/* Clears secrets: the compiler may not drop it. */
void wipe(void *data, size_t n);
int memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);
int strcmp(const char *a, const char *b);
void *memchr(const void *data, int byte, size_t size);
char *strchr(const char *s, int c);
char *strcpy(char *out, const char *s);
static inline bool all_zero(const void *data, size_t n) {
    for (const unsigned char *p = data; n; --n)
        if (*p++) return false;
    return true;
}

/* Text building: each writes a terminating NUL and returns a pointer to it;
 * decimal writes at most 10 digits, hex "0x" and the digits from the first
 * nonzero one, hex_digits the count lowest ones. */
char *stpcpy(char *out, const char *s);
char *decimal(char *out, unsigned value);
char *hex(char *out, uint64_t value);
char *hex_digits(char *out, uint64_t value, unsigned count);
size_t strspn(const char *s, const char *accept);
size_t strcspn(const char *s, const char *reject);
#endif
