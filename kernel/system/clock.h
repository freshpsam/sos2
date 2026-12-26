#ifndef SOS2_SYSTEM_CLOCK_H
#define SOS2_SYSTEM_CLOCK_H
#include <stdbool.h>
#include <stdint.h>
/* Wall time may be corrected; monotonic time, sleeps and CPU accounting never
 * use this service. No user syscall can set time or access its saved record. */
/* Minimum plausible wall time (2025-01-01 UTC, matching Update's TLS floor)
 * so spoofed SNTP cannot roll the clock back to accept long-expired certs. */
#define SYSTEM_CLOCK_MIN_SECONDS 1735689600ull
#define SYSTEM_CLOCK_END_SECONDS 4102444800ull

/* A UTC date and time of day, checked, in seconds since 1970; false when that
 * does not fit. */
bool unix_time(unsigned year, unsigned month, unsigned day, unsigned hour, unsigned minute,
               unsigned second, uint32_t *seconds);
/* From the machine's RTC (rtc_read) and the saved calibration. */
void system_clock_init(void);
/* Whether the wall time is known. */
bool system_clock_ready(void);
bool system_clock_read(uint64_t *microseconds);
/* UTC at receipt, in microseconds; saving RTC calibration is best effort. */
bool system_clock_synchronize(uint64_t microseconds);
bool system_clock_pending(void);
void system_clock_service(void);
#endif
