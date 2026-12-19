#ifndef SOS2_REDMI2_CPU_CLOCK_H
#define SOS2_REDMI2_CPU_CLOCK_H
#include <stdbool.h>
#include <stdint.h>

/* Each turn of CPU 0's loop, with the processes' user time so far: once
 * Wi-Fi's votes are in and while pages work, the cluster runs as fast as the
 * part's fuses allow (up to 1209.6 MHz, from the A53 PLL with the CPU rail at
 * the part's TURBO voltage), stepping down while the CPUs are hot
 * (cpu_clock.c); otherwise lk2nd's 800 MHz. */
void redmi2_cpu_clock_poll(uint64_t user_us);
/* Standby runs the CPU cluster at 200 MHz (GPLL0 / 4, the lowest rate in
 * Linux's msm8916 CPU table), from 800 MHz with the CPU rail as lk2nd left
 * it; waking restores the divider lk2nd chose (GPLL0 / 1, 800 MHz), and the
 * next polls the faster clock. A pending change or a source other than GPLL0
 * keeps its rate; a restore the mux does not confirm keeps 200 MHz until a
 * poll's retry, every 250 ms, takes. */
void redmi2_cpu_clock_standby(bool slow);
/* Whether the cluster may still run from the A53 PLL: a step down that did
 * not take, which the polls retry. Chip sleep must not cut its supplies. */
bool redmi2_cpu_clock_boosted(void);
/* Across a whole-chip sleep, as the vendor's ramp_up_first_cpu rewrites the
 * mux: its configuration before, and after, a changed one written back. */
uint32_t redmi2_cpu_clock_config(void);
void redmi2_cpu_clock_reapply(uint32_t cfg);

#endif
