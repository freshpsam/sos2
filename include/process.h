#ifndef SOS2_PROCESS_H
#define SOS2_PROCESS_H
#include "fdt.h"
#include "user_abi.h"
#include "arch/context.h"

void user_runtime_init(void);
void user_runtime_save(struct user_runtime *context);
void user_runtime_restore(const struct user_runtime *context);
void arm_user_run(struct user_context *context);
/* Takes the trap that interrupted the slice: its registers into the slice,
 * and the timer's interrupt acknowledged. */
void arm_trap_dispatch(struct cpu_trap *trap);
bool process_init(struct platform_devices *devices, uintptr_t dtb);
/* Room a GPU buffer's removal (vm_unmap_device) gave back at address in a
 * process's space: placing finds it again, as after an unmapping. */
struct vm_space;
void process_room_freed(struct vm_space *space, user_ptr address);
/* The scheduler's side of a CPU's loop (include/smp.h), on that CPU.
 * process_slice_begin gives it a ready thread's slice, or none: then a
 * nudge will tell it when to ask again. process_slice_end takes the slice's
 * trap: a first touch of lazy memory and the calls that concern the thread
 * and its process alone (its memory, locks, clocks and sleeps) are handled
 * there and then, under the scheduler's lock where they touch other
 * threads; the rest wait for CPU 0, which owns the devices, the network,
 * the files and the desktop. With chain, the CPU gets its next slice from
 * the same call. */
enum cpu_next {
    CPU_NEXT_NONE,  /* Nothing to run */
    CPU_NEXT_SAME,  /* slice->trap.context goes on, to the slice's end */
    CPU_NEXT_THREAD /* Another thread's slice, as from process_slice_begin */
};
struct cpu_slice;
bool process_slice_begin(unsigned cpu, struct cpu_slice *slice);
enum cpu_next process_slice_end(unsigned cpu, struct cpu_slice *slice, bool chain);
/* CPU 0's loop: the calls that threads left for it, the kernel's services,
 * the threads whose waits ended, and a nudge for each CPU that could run
 * one. On one CPU, executes one slice locally. */
void process_step(void);
/* Between the main loop's other work: the calls that threads left for CPU 0
 * are handled at once, not once a turn. */
void process_turnaround(void);
/* User time all processes have run, in microseconds, as of their last
 * completed slices: the tablet's CPU clocks follow it. */
uint64_t process_user_us(void);
/* Current settled user time across all processes, and how many CPUs run
 * user threads (secondary CPUs on SMP, or 1 on a single CPU). */
uint64_t process_cpu_us(void);
unsigned process_cpu_count(void);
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
/* A separate instance of Shell with a character terminal and no desktop slot. */
int32_t process_terminal_open(void);
/* Whether a process, even one still being reclaimed, runs this app. */
bool process_app_running(const struct app *app);
#endif
