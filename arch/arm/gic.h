#ifndef SOS2_GIC_H
#define SOS2_GIC_H
#include "machine.h"

/* The interrupt controller behind the scheduler's timer (timer.c): the
 * timer's own interrupt on each CPU, and SGI 1, which wakes one idle in WFI.
 * gicv2.c for QEMU and the phones, gicv3.c for the tablet; kernel/build.mk
 * links one. What can fail returns why, for the panic screen, or 0. */
enum { WAKE_SGI = 1, GIC_NONE = 1023 };

/* On CPU 0, once: whether the controller is the one expected. */
const char *gic_identify(const struct timer_route *route);
/* On each CPU, CPU 0 first, which also sets up what they share: its interface
 * and its timer's interrupt, then timer_routed. */
const char *gic_cpu_init(bool first);
/* The interrupt this CPU's interface offers, or GIC_NONE. */
uint32_t gic_offered(void);
/* The timer's interrupt, once it is stopped: no longer pending, and whether
 * that has reached the interface. */
void gic_timer_clear(void);
const char *gic_timer_gone(void);
/* The interrupt taken, its number in the low 10 bits, and its end. */
uint32_t gic_acknowledge(void);
void gic_end(uint32_t acknowledged);
/* This CPU's SGI 1 enabled at the timer's priority, and one sent to itself:
 * what gic_wake takes to send the next, or 0. */
uint64_t gic_wake_init(void);
void gic_wake(uint64_t route);
void gic_wake_clear(void);

/* timer.c's bounded live check: this CPU's virtual timer reaches its
 * interface, and leaves it once stopped. Its compare register then holds
 * `compare`, as before. */
const char *timer_routed(uint64_t compare);
/* Whether the interface comes to offer an interrupt (the timer's once that
 * has fired), or GIC_NONE, within 20 ms of start. */
bool timer_offered(uint32_t id, uint64_t start);
#endif
