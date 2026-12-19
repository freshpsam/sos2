#ifndef SOS2_CPU_LOAD_H
#define SOS2_CPU_LOAD_H
#include <stdbool.h>
#include <stdint.h>

/* The load the boards raise their CPU clocks for (boards' cpu_clock.c), from
 * the user time all processes have run (process_user_us): a 20 ms window
 * with 2 ms of it, a tenth of one CPU, is busy, and pages work until a
 * second has passed without a busy window. An idle page's 8 ms timer stays
 * below; loading, scrolling and video stay above. */
enum { CPU_LOAD_WINDOW_US = 20000, CPU_LOAD_BUSY_US = 2000, CPU_LOAD_IDLE_US = 1000000 };

struct cpu_load {
    uint64_t window_at, window_user, busy_at;
};

/* Whether a window closed by now, and then in *busy whether it was busy. */
static inline bool cpu_load_window(struct cpu_load *l, uint64_t now, uint64_t user_us, bool *busy) {
    if (now - l->window_at < CPU_LOAD_WINDOW_US) return false;
    *busy = user_us - l->window_user >= CPU_LOAD_BUSY_US;
    l->window_at = now;
    l->window_user = user_us;
    if (*busy) l->busy_at = now;
    return true;
}

/* Pages work: a window was busy within the last CPU_LOAD_IDLE_US. */
static inline bool cpu_load_working(const struct cpu_load *l, uint64_t now) {
    return l->busy_at && now - l->busy_at < CPU_LOAD_IDLE_US;
}
#endif
