#ifndef SOS2_THREAD_H
#define SOS2_THREAD_H
#include "process.h"
#include "platform.h"
#include "storage/fs.h"

/* The processes and their threads, between the files that share them:
 * process.c starts, schedules and ends them, syscall.c has the calls that
 * CPU 0 handles, and which process may make them, and app_run.c Shell's
 * test runs. */
enum thread_state {
    T_UNUSED,
    T_READY,
    T_SLEEP,
    T_WAIT,
    T_CALL, /* Parked with a trap for CPU 0: a call of its, or a fault that ends the process */
    T_SERVICE,
    T_MEMORY,
    T_QUIESCE,
    T_GPU,
    T_EVENT, /* Waiting for desktop events or terminal input, with a deadline */
    T_DONE   /* Its process has stopped */
};

/* Unmappings of MEMORY_JOB_PAGES pages (1 MiB) or more take
 * MEMORY_SLICE_PAGES a turn of the kernel's loop, about 0.1 ms on the Nexus
 * 5, while their thread waits (T_MEMORY): one of 60 MiB held every other
 * call for CPU 0 and the desktop for tens of ms there. */
#define MEMORY_JOB_PAGES   256
#define MEMORY_SLICE_PAGES 32

/* A thread's big unmapping (kernel/memory/vm.h). */
struct memory_job {
    user_ptr address;
    unsigned count, done;
    bool finish; /* Its last step waits in T_QUIESCE. */
};

struct thread {
    struct user_context context;
    struct user_runtime runtime;
    enum thread_state state;
    uint32_t id;
    user_ptr completion;
    user_ptr wait_address;
    uint64_t wait_epoch; /* vm_epoch() when wait_address was last found mapped */
    uint32_t suspended;
    uint32_t gpu_fence; /* T_GPU: the job it waits for (gpu/client.h) */
    unsigned running_cpu; /* The CPU that runs it, plus one */
    unsigned last_cpu;    /* The CPU that last ran it */
    bool resume;
    uint32_t fault; /* T_CALL: nonzero vector for a trap that ends the process */
    user_ptr fault_address;
    uint64_t deadline, cpu_us, slice_deadline;
    struct memory_job memory;
};

/* One test per Shell. CPU 0 owns this record until the child is reaped
 * and its Shell has collected the result (or has gone away). */
struct app_run {
    struct process *child;
    struct page *preview;
    uint64_t deadline, last_frame;
    unsigned consumed, tail;
    bool orphan, surface_told;
    struct user_run_request request;
    struct user_run_result result;
};

struct process {
    struct process *next;
    struct vm_space space;
    struct gpu_client *gpu; /* SYS_GPU buffers and jobs, if any */
    struct thread threads[USER_THREAD_MAX];
    unsigned next_thread, next_service_thread;
    uint32_t next_tid, peak_pages;
    struct fs_space files;
    uint32_t pid;
    uint64_t cpu_us;
    bool ended; /* It exited, faulted or was closed: none of its threads runs again */
    bool reap_pending, restart;
    /* process_web_park: once reaped, the record keeps the page's slot, and the
     * desktop its entry, until process_web_resume starts it again. */
    bool parked;
    bool terminal; /* Telnet owns this Shell. It has no desktop page. */
    struct app_run *owned, *test; /* Shell's run, or the run this process is */
    const struct app *app; /* Its program and storage; NULL: a web page */
    uint32_t caps;         /* What it may do (enum process_cap) */
    unsigned running_mask; /* The CPUs running its threads */
    unsigned quiescing;    /* Threads waiting for running_mask to empty: none starts */
    unsigned calls;        /* Threads in T_CALL */
    unsigned thread_end;   /* One past the last of threads[] in use since the start */
    unsigned memory_jobs;  /* Threads with a memory_job under way */
    unsigned event_waits;  /* Threads in T_EVENT */
    unsigned surface;      /* Its surface's shared block (vm_surface_create), or 0 */
};

/* What a process may do, by its role (role_caps). */
enum process_cap {
    CAP_CORE       = 1u << 0,  /* exit, clocks, random bytes, memory, waits, files */
    CAP_THREADS    = 1u << 1,  /* more threads, and /lib/gles mapped */
    CAP_ENGINE     = 1u << 2,  /* the JIT window, suspension, file locks, SYS_BROWSER */
    CAP_NET        = 1u << 3,  /* outbound TCP */
    CAP_SURFACE    = 1u << 4,  /* a surface, its events, haptic taps */
    CAP_TEXT       = 1u << 5,  /* the screen keyboard and the clipboard */
    CAP_MULTITOUCH = 1u << 6,
    CAP_MEDIA      = 1u << 7,  /* audio streams and the GPU */
    CAP_TERMINAL   = 1u << 8,
    CAP_SHELL      = 1u << 9,  /* test runs, trial starts and boot logs */
    CAP_UPDATE     = 1u << 10, /* installing an update, restarting */
    CAP_DOWNLOAD   = 1u << 11, /* restarting into download mode */
};

/* When a wait of timeout microseconds that starts now ends. */
static inline uint64_t deadline_after(uint32_t timeout) {
    return timeout == USER_THREAD_WAIT_FOREVER ? UINT64_MAX : time_us() + timeout;
}

static inline bool fits_u32(user_reg value) {
#ifdef __LP64__
    return value <= UINT32_MAX;
#else
    (void)value;
    return true;
#endif
}

/* process.c */
int32_t create_thread(struct process *p, user_ptr address);
void exit_thread(struct process *p, struct thread *t);
void resume_thread(struct thread *t);
void set_ended(struct process *p);
int32_t open_slot(const struct app *app, bool terminal, struct app_run *test);

/* syscall.c */
uint32_t role_caps(const struct process *p);
user_result memory_map(struct process *p, user_ptr lower, user_ptr upper, unsigned count,
                       uint32_t flags);
user_result memory_sync(const struct process *p, user_ptr address, user_reg size);
int32_t input_read(struct process *p, const user_reg *r);
user_result syscall(struct process *p, struct thread *t);
bool needs_quiescence(const struct process *p, const user_reg *r);
user_result service_call(struct process *p, const user_reg *r);

/* app_run.c */
int32_t run_call(struct process *p, user_reg op, user_ptr address, user_ptr screen,
                 user_reg screen_size);
int32_t capture(struct process *p, user_ptr address, user_reg size);
void end_run(struct app_run *run, unsigned reason);
void release_run(struct app_run *run);
#endif
