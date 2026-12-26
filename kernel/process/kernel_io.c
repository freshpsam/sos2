#include "kernel_io.h"
#include "platform.h"
#include "arch/context.h"

/* The first page is unmapped by vm_init. No user context runs on this stack. */
unsigned char kernel_io_stack[4096 + 65536] __attribute__((aligned(4096))) CPU_PRIVATE;
static uintptr_t caller_sp, worker_sp;
static void (*job)(void *);
static void *job_argument;
static bool busy, active;

bool kernel_io_busy(void) { return busy; }

bool kernel_io_active(void) { return active; }

/* Saves this kernel context's stack pointer in *save and resumes the one at
 * restore (the architecture's entry.S). */
void kernel_switch(uintptr_t *save, uintptr_t restore);

static _Noreturn void worker_entry(void) {
    job(job_argument);
    busy = false;
    kernel_io_wait();
    panic("completed service worker resumed");
}

void kernel_io_start(void (*work)(void *), void *argument) {
    if (busy || active) panic("service worker already active");
    job = work;
    job_argument = argument;
    /* What the first switch to the worker pops. */
    uintptr_t *frame =
        (uintptr_t *)(kernel_io_stack + sizeof(kernel_io_stack)) - KERNEL_FRAME_WORDS;
    memset(frame, 0, KERNEL_FRAME_WORDS * sizeof(*frame));
    frame[KERNEL_FRAME_PC] = (uintptr_t)worker_entry;
    worker_sp = (uintptr_t)frame;
    busy = true;
}

void kernel_io_step(void) {
    if (!busy) return;
    active = true;
    kernel_switch(&caller_sp, worker_sp);
    active = false;
}

void kernel_io_wait(void) {
    if (active) kernel_switch(&worker_sp, caller_sp);
}

void kernel_io_pause(uint64_t us) {
    for (uint64_t start = time_us(); time_us() - start < us;) kernel_io_wait();
}
