#ifndef SOS2_PROCESS_H
#define SOS2_PROCESS_H
#include "fdt.h"
#include "arch/context.h"

void user_runtime_init(void);
void user_runtime_save(struct user_runtime *context);
void user_runtime_restore(const struct user_runtime *context);
void arm_user_run(struct user_context *context);
/* Ends the slice the trap interrupted, saving its context for the kernel. */
void arm_trap_dispatch(struct cpu_trap *trap);
bool process_init(struct platform_devices *devices, uintptr_t dtb);
/* Collect worker completions and dispatch bounded slices between UI iterations.
 * On one CPU, executes one slice locally. Kernel services stay on the boot CPU. */
void process_step(void);
/* Between the main loop's other work: system calls that workers brought are
 * handled and their threads sent back at once, not once a turn. */
void process_turnaround(void);
/* User time all processes have run, in microseconds, as of their last
 * completed slices: the tablet's CPU clocks follow it. */
uint64_t process_user_us(void);
/* An open process, including one loading or being reaped. A parked page's
 * empty desktop slot alone does not need the fast clocks. */
bool process_active(void);
/* After process_step: time before the next thread or device needs a turn. */
uint32_t process_idle_us(uint32_t poll_us);
/* Standby: stop starting user slices; kernel services keep running. */
void process_freeze(bool freeze);
/* Trusted shell only. Close waits for in-flight slices before reclaiming RAM. */
int32_t process_web_control(unsigned slot, bool restart);
/* Low memory (page_host.c): a web page's process ends, as on Close, and its
 * memory returns to the pool, but its slot stays, so that the page host can
 * keep its entry and start it again with process_web_resume. */
int32_t process_web_park(unsigned slot);
int32_t process_web_resume(unsigned slot);
/* Whether a process that stopped (closed, faulted or parked) still has
 * memory to give back to the pool. */
bool process_reclaiming(void);
/* Whether a slot's process has sound waiting to play (audio_process_playing). */
bool process_playing(unsigned slot);
/* Allocate a new isolated page; returns its zero-based identifier or an error. */
int32_t process_web_open(void);
/* Start an app (include/apps.h) in a new slot, like a page; same results. */
struct app;
int32_t process_app_open(const struct app *app);
/* Whether a process, even one still being reclaimed, runs this app. */
bool process_app_running(const struct app *app);
#endif
