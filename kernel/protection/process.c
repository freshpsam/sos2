#include "process.h"
#include "gpu_client.h"
#include "elf_load.h"
#include "platform.h"
#include "kernel_graphics.h"
#include "page_host.h"
#include "runtime_files.h"
#include "apps.h"
#include "userdata_apps.h"
#include "system_clock.h"
#include "battery.h"
#include "fs.h"
#include "entropy.h"
#include "network.h"
#include "telnet.h"
#include "audio.h"
#include "machine.h"
#include "smp.h"
#include "kernel_io.h"
#include "boot_progress.h"
#include "system_update.h"
#include "spinlock.h"
#include "usb_host.h"
#ifdef SOS2_BOARD_REDMI2
#include "redmi2_startup.h"
#include "redmi2_adreno.h"
#endif
#include <stddef.h>

enum state { RUNNABLE, FAULTED, EXITED };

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

/* A thread's time on a CPU before another ready thread may have it. */
#define SLICE_US 5000

/* A thread's big unmapping (include/vm.h). */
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
    uint32_t gpu_fence; /* T_GPU: the job it waits for (gpu_client.h) */
    unsigned running_cpu; /* The CPU that runs it, plus one */
    unsigned last_cpu;    /* The CPU that last ran it */
    bool resume;
    uint32_t fault; /* T_CALL: nonzero vector for a trap that ends the process */
    user_ptr fault_address;
    uint64_t deadline, cpu_us, slice_deadline;
    struct memory_job memory;
};

/* What first-fit searches in the heap or the JIT window found: no free run of
 * count pages or more starts at a multiple of alignment pages between the
 * range's start and address. Mapping keeps that true and unmapping lowers it
 * (lower_hints), so a search for count pages starts at address instead of
 * walking every mapped page's table entries (uncached) from the start, as
 * JavaScriptCore's per-block mappings would otherwise make every search do. */
struct range_hint {
    user_ptr address;
    unsigned count; /* 0: unused */
    unsigned alignment;
};

#define RANGE_HINTS 4

/* One test per Shell. CPU 0 owns this record until the child is reaped
 * and its Shell has collected the result (or has gone away). */
#define RUN_EVENTS 16u
struct app_run {
    struct process *child;
    struct page *preview;
    uint64_t deadline, last_frame;
    unsigned consumed, tail;
    bool orphan, surface_told, focus_told, interactive, multitouch, touching, raw;
    unsigned delivered, queued;
    struct user_event events[RUN_EVENTS];
    struct user_run_request request;
    struct user_run_result result;
};
#define RUN_PAGES ((sizeof(struct app_run) + PAGE_SIZE - 1) / PAGE_SIZE)

static void release_run(struct app_run *run) {
    page_host_preview_close(run->preview);
    vm_cpu_free(run, RUN_PAGES);
}

struct process {
    struct process *next;
    struct vm_space space;
    struct range_hint hints[2][RANGE_HINTS]; /* The heap's, then the JIT window's */
    unsigned next_hint[2];
    struct gpu_client *gpu; /* SYS_GPU buffers and jobs, if any */
    struct thread threads[USER_THREAD_MAX];
    unsigned next_thread, next_service_thread;
    uint32_t next_tid, peak_pages;
    struct fs_space files;
    enum state state;
    uint32_t pid;
    uint64_t cpu_us;
    bool reap_pending, restart;
    /* process_web_park: once reaped, the record keeps the page's slot, and the
     * desktop its entry, until process_web_resume starts it again. */
    bool parked;
    bool terminal; /* Telnet owns this Shell. It has no desktop page. */
    struct app_run *owned, *test; /* Shell's run, or the run this process is */
    const struct app *app; /* Its program and storage; NULL: a web page */
    unsigned running_mask; /* The CPUs running its threads */
    unsigned quiescing;    /* Threads waiting for running_mask to empty: none starts */
    unsigned calls;        /* Threads in T_CALL */
    unsigned thread_end;   /* One past the last of threads[] in use since the start */
    unsigned memory_jobs;  /* Threads with a memory_job under way */
    unsigned event_waits;  /* Threads in T_EVENT */
    unsigned surface;      /* Its surface's shared block (vm_surface_create), or 0 */
};

#define PROCESS_PAGES ((sizeof(struct process) + PAGE_SIZE - 1) / PAGE_SIZE)
static struct process *processes;
static struct process *next_process, *next_io;

static struct process *process_for(unsigned slot) {
    for (struct process *p = processes; p; p = p->next)
        if (p->pid == slot + 1) return p;
    return 0;
}

/* The scheduler's lock (include/spinlock.h) holds the list of processes and
 * their states, every thread's state, deadline, suspension and CPU,
 * running_mask, quiescing, the calls that wait for CPU 0, the idle CPUs and
 * the times. A thread is its CPU's from the moment that CPU takes it
 * (running_cpu) until it parks it again, both under the lock, the second
 * with the registers saved; CPU 0's while it is in T_CALL, T_SERVICE,
 * T_MEMORY, T_QUIESCE, T_GPU or T_EVENT; otherwise the lock's holder's. Only CPU 0
 * adds, removes and restarts processes, so it walks the list without the
 * lock, and it alone makes a thread unused or used. */
static struct spinlock sched SPINLOCK_DATA;
static unsigned idle_cpus; /* CPUs that found no thread and wait for a nudge */
static struct process *current;
static struct thread *current_thread;
static bool random_ready;
static unsigned baseline_pages;

/* What each CPU runs, and its user time not yet added to the totals: each
 * CPU writes its own at every trap, so they share no cache line. */
static struct {
    struct process *process;
    struct thread *thread;
    uint64_t us;
} __attribute__((aligned(64))) running[CPU_MAX];

static uint64_t user_us;
/* CPU 0's copy from its last turn at the scheduler, for the clocks'
 * governors, which ask every turn of its loop. */
static uint64_t user_us_seen;
static struct process *io_owner;
static bool frozen;
static struct thread *io_thread;
static bool background_turn;

static void remove_process(struct process *p) {
    spin_lock(&sched);
    struct process **link = &processes;
    while (*link && *link != p) link = &(*link)->next;
    if (!*link) panic("process list ownership");
    *link = p->next;
    if (next_process == p) next_process = p->next ? p->next : processes;
    user_us_seen = user_us;
    spin_unlock(&sched);
    if (next_io == p) next_io = p->next ? p->next : processes;
    vm_cpu_free(p, PROCESS_PAGES);
}

static void set_state(struct process *p, enum state state) {
    spin_lock(&sched);
    p->state = state;
    spin_unlock(&sched);
}

/* Idle CPUs for count threads that became ready, taken with the lock held
 * and nudged once it is released: each then looks for a thread, and says so
 * again if it finds none. */
static unsigned claim_idle(unsigned count) {
    unsigned mask = 0;
    for (unsigned cpu = 1; cpu < CPU_MAX && count && idle_cpus; ++cpu)
        if (idle_cpus & (1u << cpu)) {
            idle_cpus &= ~(1u << cpu);
            mask |= 1u << cpu;
            --count;
        }
    return mask;
}

/* The same for one thread: the CPU that last ran it, if that one waits, for
 * what its caches still hold of the thread; it may still be looking for
 * work, too, before it sleeps. */
static unsigned claim_for(const struct thread *t) {
    unsigned bit = 1u << t->last_cpu;
    if (!t->last_cpu || !(idle_cpus & bit)) return claim_idle(1);
    idle_cpus &= ~bit;
    return bit;
}

static void nudge(unsigned mask) {
    for (unsigned cpu = 1; mask >> cpu; ++cpu)
        if (mask & (1u << cpu)) cpu_nudge(cpu);
}

/* CPU 0 gives a thread it held back to the scheduler. */
static void make_ready(struct thread *t) {
    spin_lock(&sched);
    t->state = T_READY;
    unsigned mask = claim_for(t);
    spin_unlock(&sched);
    nudge(mask);
}

extern char __image_start[], __image_end[];

/* sos2.jsc=OPTIONS: engine options for every web page process,
 * comma-separated (programs/browser/web_main.cpp): JavaScriptCore's, to
 * compare the engine's tiers without rebuilding it, and the browser's own
 * testRunner=true for tools/wpt.py. */
static char engine_options[USER_START_OPTIONS_MAX];
static const char browser_program[] = "/bin/browser";
/* The GL library (sdk/gles), which every process maps; programs that link
 * libgles use it. */
static const char gl_library[] = "/lib/gles";

/* The CPUs that run threads: CPU 0 keeps to the kernel's services when
 * others run. */
static unsigned thread_cpus(void) {
    unsigned count = (unsigned)__builtin_popcount(smp_online());
    return count > 1 ? count - 1 : 1;
}

/* When a wait of timeout microseconds that starts now ends. */
static uint64_t deadline_after(uint32_t timeout) {
    return timeout == USER_THREAD_WAIT_FOREVER ? UINT64_MAX : time_us() + timeout;
}

/* A new surface's block, mapped read-only at USER_SURFACE_BASE; 0 if not. */
static unsigned map_surface(struct vm_space *space, uint32_t width, uint32_t height) {
    size_t bytes = (size_t)width * height * 4;
    if (bytes > USER_SURFACE_END - USER_SURFACE_BASE) return 0;
    unsigned pages = (unsigned)((bytes + PAGE_SIZE - 1) / PAGE_SIZE);
    unsigned block = vm_surface_create(pages);
    if (block && !vm_map_shared_all(space, block, USER_SURFACE_BASE, 0, pages, VM_READ)) return 0;
    return block;
}

static void engine_options_init(const char *args) {
    (void)boot_argument_copy(args, "sos2.jsc=", engine_options, sizeof(engine_options));
}

static bool spawn(struct process *p, uint32_t pid, const struct app *app) {
    spin_lock(&sched);
    *p = (struct process){.next = p->next, .pid = pid, .state = RUNNABLE, .app = app,
                          .terminal = p->terminal, .test = p->test};
    spin_unlock(&sched);
    const struct runtime_file *program = app ? app->program : runtime_file_find(browser_program);
    if (!program && (!app || app->system)) return false;
    /* A failed start is removed without another reap: release the per-process
     * file tables here, or the pool baseline check would report a leak. */
    const char *name = app ? app->id : "browser";
    if (!fs_space_init(&p->files, name, app && !app->system, p->test != 0)) {
        fs_space_close(&p->files);
        return false;
    }
    if (!vm_create(&p->space)) {
        fs_space_close(&p->files);
        return false;
    }
    /* Built apps are verified and loaded directly from the data volume. */
    user_ptr entry;
    uint32_t size = program ? program->size : 0;
    const void *image = program ? runtime_file_data(program) : 0;
    bool loaded = program ? elf_load(&p->space, image, size, app ? ELF_APP : ELF_ENGINE, &entry)
                          : userdata_app_launch(app, p->test ? &p->test->request : 0,
                                                &p->space, &entry);
    if (!loaded) goto failed;
    const struct runtime_file *library = runtime_file_find(gl_library);
    /* The library's entry is its header (sdk/runtime/library.h). */
    user_ptr header = 0;
    if (library &&
        !elf_load(&p->space, runtime_file_data(library), library->size, ELF_LIBRARY, &header))
        goto failed;
    /* The stack takes its pages as it grows into them. */
    user_ptr bottom = USER_STACK_BOTTOM, top = USER_STACK_TOP;
    if (!vm_reserve(&p->space, bottom, (unsigned)((top - bottom) / PAGE_SIZE), VM_READ | VM_WRITE))
        goto failed;
    uint32_t surface_width = 0, surface_height = 0;
    if (!p->terminal) page_host_surface_size(&surface_width, &surface_height);
    if (surface_width && !(p->surface = map_surface(&p->space, surface_width, surface_height)))
        goto failed;
    struct user_start start = {.stack = bottom,
                               .stack_size = top - bottom,
                               .process = pid,
                               .cpus = thread_cpus(),
                               .surface_width = surface_width,
                               .surface_height = surface_height,
                               .library = header,
                               .surface = p->surface ? USER_SURFACE_BASE : 0,
#if defined(__x86_64__) || defined(__i386__)
                               /* x86 user code cannot read the counter's. */
                               .counter_frequency = arch_counter_frequency()
#endif
    };
    if (!app && engine_options[0]) {
        size_t n = strlen(engine_options) + 1;
        top = (top - n) & ~(user_ptr)(USER_STACK_ALIGN - 1);
        start.options = top;
        if (!vm_copy_to_user(&p->space, top, engine_options, n)) goto failed;
    }
    /* The start block (include/user_abi.h) tops the first thread's stack. */
    top = (top - sizeof(start)) & ~(user_ptr)(USER_STACK_ALIGN - 1);
    if (!vm_copy_to_user(&p->space, top, &start, sizeof(start))) goto failed;
    /* A desktop Close/Open can arrive while the worker yields. Keep the
     * partial image owned until reaping, and never run a cancelled load. */
    if (p->state != RUNNABLE) return true;
    if (p->test) p->test->deadline = deadline_after(USER_RUN_TIMEOUT_US);
    p->next_tid = 2;
    p->peak_pages = p->space.mapped_pages;
    spin_lock(&sched);
    p->threads[0] = (struct thread){
        .state = T_READY, .id = 1, .context = {.r = {top}, USER_CONTEXT_FIELDS(entry, top)}};
    p->thread_end = 1;
    unsigned mask = claim_idle(1);
    spin_unlock(&sched);
    nudge(mask);
    return true;
failed:
    vm_destroy(&p->space);
    /* A surface made but never mapped has no space to release it. */
    vm_shared_trim();
    fs_space_close(&p->files);
    return false;
}

bool process_init(struct platform_devices *devices, uintptr_t dtb) {
    if (!runtime_files_init(devices, dtb, (uintptr_t)__image_start, (uintptr_t)__image_end)) {
        if (devices->has_initrd_start || devices->has_initrd_end) return false;
    }
    engine_options_init(devices->bootargs);
    system_update_init(devices);
    apps_init();
    page_host_redraw();
    boot_progress_report(BOOT_MEMORY, 0, 0);
    if (!machine_init(devices) || !vm_init(devices, dtb)) return false;
    if (!timer_init(&machine_get()->timer)) panic(timer_error());
    user_runtime_init();
    smp_init(devices);
    boot_progress_report(BOOT_STORAGE, 0, 0);
    fs_init(devices);
    userdata_apps_load();
    page_host_redraw();
    boot_progress_report(BOOT_SECURITY, 0, 0);
    random_ready = entropy_init(devices);
    boot_progress_report(BOOT_NETWORK, 0, 0);
    network_init(devices);
    audio_init(devices);
    boot_progress_report(BOOT_CLOCK, 0, 0);
    const struct system_clock_ops clock = {rtc_read, rtc_kind()};
    system_clock_init(&clock);
    battery_init();
    battery_service(0); /* First bus setup/sample belongs to the loading screen. */
    page_host_device_status(random_ready, fs_persistent_ready(), fs_session_only());
    page_host_entropy_status(random_ready, entropy_error());
#ifdef SOS2_BOARD_REDMI2
    /* Long-lived driver buffers belong to the system, not a browser process.
     * Finish loading-screen services before recording the reclamation baseline,
     * including an Adreno arena retained after a failed start. */
    redmi2_startup_wait_wifi();
    redmi2_adreno_init();
#endif
    baseline_pages = pages_available() + apps_held_pages();
    return true;
}

static struct thread *thread_by_id(struct process *p, uint32_t id) {
    for (unsigned i = 0; i < p->thread_end; ++i)
        if (p->threads[i].state != T_UNUSED && p->threads[i].id == id) return &p->threads[i];
    return 0;
}

static bool store_word(struct process *p, user_ptr address, uint32_t value) {
    uint32_t *word = (uint32_t *)vm_resolve(&p->space, address, VM_WRITE);
    if ((address & 3) || !word) return false;
    arch_memory_barrier();
    __atomic_store_n(word, value, __ATOMIC_RELAXED);
    return true;
}

/* With the lock held: wakes up to count threads that wait for the word and
 * claims a CPU for each, which the caller nudges (*idle). */
static unsigned wake_word(struct process *p, user_ptr address, unsigned count, unsigned *idle) {
    unsigned woken = 0;
    *idle = 0;
    for (unsigned i = 0; i < p->thread_end && woken < count; ++i) {
        struct thread *t = &p->threads[i];
        if (t->state == T_WAIT && t->wait_address == address) {
            t->state = T_READY;
            t->context.r[0] = 0;
            *idle |= claim_for(t);
            ++woken;
        }
    }
    return woken;
}

/* Whether the process may use [address, address + size) so, counting the
 * pages it has not touched yet, which this leaves untouched. */
static bool range_allows(const struct process *p, user_ptr address, size_t size,
                         unsigned permissions) {
    if (!size || size - 1 > (user_ptr)-1 - address) return false;
    user_ptr last = (address + (size - 1)) & ~(user_ptr)(PAGE_SIZE - 1);
    for (user_ptr page = address & ~(user_ptr)(PAGE_SIZE - 1);; page += PAGE_SIZE) {
        if (!vm_allows(&p->space, page, permissions)) return false;
        if (page == last) return true;
    }
}

/* SYS_THREAD_SUSPEND's struct user_thread_context: the saved registers and,
 * on the 64-bit systems, the SIMD and floating-point state, which garbage
 * collectors also scan for pointers. */
static bool copy_thread_context(struct process *p, user_ptr address, const struct thread *t) {
#ifdef __aarch64__
    struct user_thread_context out;
    _Static_assert(sizeof(out.r) + 3 * sizeof(out.sp) == sizeof(t->context) &&
                       sizeof(out.v) == sizeof(t->runtime.v),
                   "thread context layout");
    memcpy(&out, &t->context, sizeof(t->context));
    memcpy(out.v, t->runtime.v, sizeof(out.v));
    out.fpsr = t->runtime.fpsr;
    out.fpcr = t->runtime.fpcr;
    return vm_copy_to_user(&p->space, address, &out, sizeof(out));
#elif defined(__x86_64__) || defined(__i386__)
    /* XMM0-15 (x86: XMM0-7) and MXCSR from FXSAVE's image (zero for a thread
     * never saved). */
    struct user_thread_context out = {0};
    _Static_assert(sizeof(out.r) + 3 * sizeof(out.sp) == sizeof(t->context),
                   "thread context layout");
    memcpy(&out, &t->context, sizeof(t->context));
    if (t->runtime.valid) {
        memcpy(out.xmm, t->runtime.fxsave + 160, sizeof(out.xmm));
        memcpy(&out.mxcsr, t->runtime.fxsave + 24, sizeof(out.mxcsr));
    }
    return vm_copy_to_user(&p->space, address, &out, sizeof(out));
#else
    _Static_assert(sizeof(struct user_thread_context) == sizeof(t->context),
                   "thread context layout");
    return vm_copy_to_user(&p->space, address, &t->context, sizeof(t->context));
#endif
}

static int32_t create_thread(struct process *p, user_ptr address) {
    struct user_thread_start start;
    if (!vm_copy_from_user(&p->space, &start, address, sizeof(start))) return USER_EFAULT;
    if (!arch_user_entry_valid(start.entry) || !vm_allows(&p->space, start.entry, VM_EXEC) ||
        (start.stack & (USER_STACK_ALIGN - 1)) || (start.size & (USER_STACK_ALIGN - 1)) ||
        start.size < PAGE_SIZE || start.size > 4 * 1024 * 1024 ||
        !range_allows(p, start.stack, start.size, VM_WRITE) ||
        (start.tls && !range_allows(p, start.tls, 4, VM_READ)) ||
        (start.completion &&
         ((start.completion & 3) || !range_allows(p, start.completion, 4, VM_WRITE))))
        return USER_EINVAL;
    unsigned index = 0;
    while (index < USER_THREAD_MAX && p->threads[index].state != T_UNUSED) ++index;
    if (index == USER_THREAD_MAX || p->next_tid > INT32_MAX) return USER_EAGAIN;
    uint32_t id = p->next_tid++;
    if (start.completion && !store_word(p, start.completion, id)) return USER_EFAULT;
    spin_lock(&sched);
    p->threads[index] =
        (struct thread){.state = T_READY,
                        .id = id,
                        .completion = start.completion,
                        .runtime = {.thread_pointer = start.tls},
                        .context = {.r = {start.argument},
                                    USER_CONTEXT_FIELDS(start.entry, start.stack + start.size)}};
    if (index >= p->thread_end) p->thread_end = index + 1;
    unsigned mask = claim_idle(1);
    spin_unlock(&sched);
    nudge(mask);
    return (int32_t)id;
}

/* The thread is gone at once: its completion word tells the process, which
 * keeps what it wants of the thread itself. The last one ends the process. */
static void exit_thread(struct process *p, struct thread *t) {
    /* The word first: a thread about to wait for it reads it under the lock. */
    user_ptr completion = t->completion;
    if (completion) store_word(p, completion, 0);
    spin_lock(&sched);
    *t = (struct thread){0};
    unsigned mask = 0;
    if (completion) wake_word(p, completion, USER_THREAD_MAX, &mask);
    bool last = true;
    for (unsigned i = 0; i < p->thread_end; ++i)
        if (p->threads[i].state != T_UNUSED) last = false;
    if (last) p->state = EXITED;
    spin_unlock(&sched);
    nudge(mask);
}

/* [lower, upper) lies in the engine's JIT window (include/user_abi.h), which
 * only web page processes may use. */
static bool jit_window(const struct process *p, user_ptr lower, user_ptr upper) {
    return !p->app && lower >= USER_JIT_BASE && lower < upper && upper <= USER_JIT_END;
}

static unsigned hint_range(user_ptr address) {
    return address >= USER_JIT_BASE && address < USER_JIT_END;
}

/* Pages from address on were unmapped: a run of count pages may now start up
 * to count - 1 pages below it, at a multiple of its alignment (runs below a
 * hint are shorter than count). */
static void lower_hints(struct process *p, user_ptr address) {
    unsigned range = hint_range(address);
    user_ptr base = range ? USER_JIT_BASE : USER_HEAP_BASE;
    for (unsigned i = 0; i < RANGE_HINTS; ++i) {
        struct range_hint *hint = &p->hints[range][i];
        if (!hint->count) continue;
        user_ptr reach = (user_ptr)(hint->count - 1) * PAGE_SIZE;
        user_ptr floor = address - base > reach ? address - reach : base;
        floor &= ~((user_ptr)hint->alignment * PAGE_SIZE - 1);
        if (floor < base) floor = base;
        if (hint->address > floor) hint->address = floor;
    }
}

void process_room_freed(struct vm_space *space, user_ptr address) {
    struct process *p = (struct process *)((char *)space - offsetof(struct process, space));
    spin_lock(&space->ranges);
    lower_hints(p, address);
    spin_unlock(&space->ranges);
}

/* First-fit placement of count pages at a multiple of alignment pages in
 * [lower, upper), within the heap or the JIT window, resumed where earlier
 * searches for such runs ended. The pages come when they are first touched
 * (include/vm.h). With the space's ranges lock held, as every placing. */
static user_ptr allocate_range(struct process *p, unsigned count, unsigned alignment,
                               user_ptr lower, user_ptr upper, unsigned flags) {
    unsigned range = hint_range(lower);
    struct range_hint *hint = 0;
    for (unsigned i = 0; i < RANGE_HINTS; ++i)
        if (p->hints[range][i].count == count && p->hints[range][i].alignment == alignment)
            hint = &p->hints[range][i];
    user_ptr known = hint ? hint->address : range ? USER_JIT_BASE : USER_HEAP_BASE;
    user_ptr from = known > lower ? known : lower;
    if (from >= upper) return 0;
    user_ptr address = vm_reserve_range(&p->space, count, alignment, from, upper, flags);
    /* Only a search that covered the range from its start teaches anything;
     * a failure may be the page pool running out, not a lack of room. */
    if (address && from == known) {
        if (!hint) {
            hint = &p->hints[range][p->next_hint[range]];
            p->next_hint[range] = (p->next_hint[range] + 1) % RANGE_HINTS;
            hint->count = count;
            hint->alignment = alignment;
        }
        hint->address = address + (user_ptr)count * PAGE_SIZE;
    }
    return address;
}

/* The calling thread waits while memory_step runs its unmapping. */
static void memory_defer(struct process *p, user_ptr address, unsigned count) {
    current_thread->memory = (struct memory_job){.address = address, .count = count};
    current_thread->state = T_MEMORY;
    ++p->memory_jobs;
}

/* SYS_MEMORY_MAP, on the calling thread's CPU: count pages in [lower, upper),
 * at a multiple of the alignment its flags name. A range of just those pages
 * is the place itself, which earlier searches say nothing about; a wider one
 * is searched for the first fit. */
/* Permissions a mapping may not have: writable code outside the JIT's
 * window, or anything without read. */
static bool permissions_refused(unsigned permissions, bool jit) {
    return ((permissions & 6) == 6 && !jit) || (permissions && !(permissions & VM_READ));
}

static user_result memory_map(struct process *p, user_ptr lower, user_ptr upper, unsigned count,
                              uint32_t flags) {
    unsigned permissions = flags & 7u, shift = flags >> USER_MEMORY_ALIGN_SHIFT;
    bool jit = jit_window(p, lower, upper);
    if (((lower < USER_HEAP_BASE || upper > USER_HEAP_END) && !jit) || lower >= upper ||
        ((lower | upper) & (PAGE_SIZE - 1)) || !count || count > (upper - lower) / PAGE_SIZE ||
        shift > USER_MEMORY_ALIGN_MAX ||
        ((flags >> 3) & ((1u << (USER_MEMORY_ALIGN_SHIFT - 3)) - 1)) ||
        permissions_refused(permissions, jit))
        return USER_EINVAL;
    bool exact = count == (upper - lower) / PAGE_SIZE;
    spin_lock(&p->space.ranges);
    user_ptr address =
        exact ? vm_reserve_range(&p->space, count, 1u << shift, lower, upper, permissions)
              : allocate_range(p, count, 1u << shift, lower, upper, permissions);
    spin_unlock(&p->space.ranges);
    return address ? (user_result)address : USER_ENOMEM;
}

/* SYS_MEMORY_CHECK on the calling thread's CPU; the others on CPU 0, the
 * process quiescent (needs_quiescence). */
static user_result memory_call(struct process *p, uint32_t number, user_ptr address, unsigned count,
                               unsigned flags) {
    bool jit = jit_window(p, address, address + (user_ptr)count * PAGE_SIZE);
    if (!count || count > (USER_HEAP_END - USER_HEAP_BASE) / PAGE_SIZE || (flags & ~7u) ||
        permissions_refused(flags, jit))
        return USER_EINVAL;
    if (number == SYS_MEMORY_CHECK) {
        if ((address & (PAGE_SIZE - 1)) || address < USER_BASE || address >= USER_END ||
            count > (USER_END - address) / PAGE_SIZE)
            return USER_EINVAL;
        for (unsigned i = 0; i < count; ++i)
            if (!vm_mapped(&p->space, address + i * PAGE_SIZE)) return USER_EINVAL;
        return 0;
    }
    if ((address & (PAGE_SIZE - 1)) ||
        (!jit && (address < USER_HEAP_BASE || address >= USER_HEAP_END ||
                  count > (USER_HEAP_END - address) / PAGE_SIZE)))
        return USER_EINVAL;
    for (unsigned i = 0; i < count; ++i)
        if (!vm_mapped(&p->space, address + i * PAGE_SIZE)) return USER_EINVAL;
    if (number == SYS_MEMORY_UNMAP && count >= MEMORY_JOB_PAGES) {
        if (!vm_unmap_begin(&p->space, address, count)) return USER_EINVAL;
        memory_defer(p, address, count);
        return 0;
    }
    if (number == SYS_MEMORY_UNMAP) {
        /* One release, not a page at a time: it frees emptied tables once. */
        if (!vm_release(&p->space, address, count)) return USER_EINVAL;
        lower_hints(p, address);
        return 0;
    }
    /* The engine's shared pages and GPU buffers refuse: the pages before
     * one keep their change, as POSIX allows. */
    for (unsigned i = 0; i < count; ++i) {
        user_ptr at = address + i * PAGE_SIZE;
        bool changed = number == SYS_MEMORY_DISCARD ? vm_clear(&p->space, at)
                                                    : vm_protect(&p->space, at, flags);
        if (!changed) return USER_EINVAL;
    }
    return 0;
}

/* Both input calls can sleep until data arrives or their deadline passes. */
static inline bool fits_u32(user_reg value) {
#ifdef __LP64__
    return value <= UINT32_MAX;
#else
    (void)value;
    return true;
#endif
}

static int32_t run_call(struct process *p, user_reg op, user_ptr address);

/* Never block a child on a full capture buffer. The byte count is explicit:
 * output can contain NULs and need not be text. */
static int32_t capture(struct process *p, user_ptr address, user_reg size) {
    struct app_run *run = p->test;
    struct user_run_result *out = &run->result;
    if (size > INT32_MAX) return USER_EINVAL;
    if (size && size - 1 > (user_ptr)-1 - address) return USER_EFAULT;
    unsigned room = sizeof(out->output) - out->size;
    unsigned n = size > room ? room : (unsigned)size;
    if (n && !vm_copy_from_user(&p->space, out->output + out->size, address, n))
        return USER_EFAULT;
    out->size += n;
    if (n < size) {
        /* Keep the beginning and a rolling tail so a final diagnostic or
         * stack trace survives verbose output. Drop the middle in O(1). */
        char *tail = out->output + sizeof(out->output) - USER_RUN_TAIL;
        unsigned bytes = (unsigned)size - n;
        if (bytes > USER_RUN_TAIL) bytes = USER_RUN_TAIL;
        address += size - bytes;
        unsigned first = USER_RUN_TAIL - run->tail;
        if (first > bytes) first = bytes;
        if (!vm_copy_from_user(&p->space, tail + run->tail, address, first) ||
            !vm_copy_from_user(&p->space, tail, address + first, bytes - first))
            return USER_EFAULT;
        run->tail = (run->tail + bytes) % USER_RUN_TAIL;
        out->truncated = 1;
    }
    return (int32_t)size;
}

static int32_t input_read(struct process *p, const user_reg *r) {
    if (!fits_u32(r[1])) return USER_EINVAL;
    if (p->test) {
        struct app_run *run = p->test;
        if (r[SYSCALL_NUMBER] == SYS_TERMINAL_READ) {
            unsigned n = run->request.size - run->consumed;
            if (n > r[1]) n = (unsigned)r[1];
            if (n && !vm_copy_to_user(&p->space, r[0], run->request.input + run->consumed, n))
                return USER_EFAULT;
            run->consumed += n;
            return (int32_t)n;
        }
        if (!r[1]) return USER_EINVAL;
        if (run->surface_told && run->interactive && !run->focus_told) {
            struct user_event focus = {.type = USER_EVENT_FOCUS, .flags = USER_EVENT_FOCUSED};
            if (!vm_copy_to_user(&p->space, r[0], &focus, sizeof(focus))) return USER_EFAULT;
            run->focus_told = true;
            return 1;
        }
        if (run->surface_told) {
            unsigned head = run->delivered % RUN_EVENTS;
            unsigned count = run->queued;
            if (count > r[1]) count = (unsigned)r[1];
            if (count > RUN_EVENTS - head) count = RUN_EVENTS - head;
            if (count && !vm_copy_to_user(&p->space, r[0], run->events + head,
                                           count * sizeof(*run->events))) return USER_EFAULT;
            run->delivered += count;
            run->queued -= count;
            return (int32_t)count;
        }
        struct user_event event = {.type = USER_EVENT_SURFACE, .x = (int32_t)page_host_surface_width(),
                                   .y = USER_SURFACE_HEIGHT};
        if (!vm_copy_to_user(&p->space, r[0], &event, sizeof(event))) return USER_EFAULT;
        run->surface_told = true;
        return 1;
    }
    if (p->terminal != (r[SYSCALL_NUMBER] == SYS_TERMINAL_READ)) return USER_ENOSYS;
    if (p->terminal) return telnet_read(p->pid, &p->space, r[0], (uint32_t)r[1]);
    return page_host_event_read(p->pid - 1, &p->space, r[0], (uint32_t)r[1]);
}

/* The calls that CPU 0 handles: the devices', the network's, the files' and
 * the desktop's, and those that change threads or need the process
 * quiescent. local_call has the others. The thread is in T_CALL, or ready
 * in a quiescent process, and keeps its state unless the call says other. */
static void syscall(struct process *p) {
    struct thread *t = current_thread;
    user_reg *r = t->context.r;
    if (r[SYSCALL_NUMBER] == SYS_APP_RUN && r[0] == USER_RUN_TESTING) {
        r[0] = p->test != 0;
        return;
    }
    if (r[SYSCALL_NUMBER] == SYS_APP_RUN && r[0] == USER_RUN_INTERACTIVE) {
        r[0] = p->test && p->test->interactive;
        return;
    }
    /* An unattended test has no access to live devices, other applications,
     * the network, or the user's clipboard. CPU, memory and file calls have
     * their normal checks, with private RAM mounts for writable paths. */
    if (p->test && r[SYSCALL_NUMBER] > SYS_VOLUME_INFO) {
        switch (r[SYSCALL_NUMBER]) {
            case SYS_SURFACE_PRESENT:
            case SYS_TERMINAL_READ:
            case SYS_TERMINAL_WRITE:
            case SYS_EVENT_READ: break;
            case SYS_SURFACE_MULTITOUCH:
                if (r[0] > 1) { r[0] = (user_reg)USER_EINVAL; return; }
                p->test->multitouch = r[0] != 0;
                r[0] = 0;
                return;
            case SYS_SURFACE_KEYBOARD:
            case SYS_GAMEPAD_READ: r[0] = 0; return;
            default: r[0] = (user_reg)USER_ENOSYS; return;
        }
    }
    switch (r[SYSCALL_NUMBER]) {
        case SYS_APP_RUN: r[0] = (user_reg)run_call(p, r[0], r[1]); break;
        case SYS_PROCESS_EXIT:
            if (p->test) p->test->result.status = (int32_t)r[0];
            set_state(p, EXITED);
            break;
        case SYS_THREAD_CREATE: r[0] = (user_reg)create_thread(p, r[0]); break;
        case SYS_THREAD_EXIT: exit_thread(p, t); break;
        case SYS_THREAD_SUSPEND:
        case SYS_THREAD_RESUME: {
            if (!fits_u32(r[0])) {
                r[0] = (user_reg)USER_ESRCH;
                break;
            }
            struct thread *target = thread_by_id(p, (uint32_t)r[0]);
            if (!target || target->state == T_DONE) {
                r[0] = (user_reg)USER_ESRCH;
                break;
            }
            if (target == t) {
                r[0] = (user_reg)USER_EDEADLK;
                break;
            }
            /* Suspending finds the process quiescent, the thread's registers
             * saved for the caller that asks for them; resuming need not. */
            if (r[SYSCALL_NUMBER] == SYS_THREAD_SUSPEND) {
                if (target->suspended == 16) r[0] = (user_reg)USER_EAGAIN;
                else if (r[1] && !copy_thread_context(p, r[1], target))
                    r[0] = (user_reg)USER_EFAULT;
                else {
                    ++target->suspended;
                    r[0] = 0;
                }
            } else if (!target->suspended) r[0] = (user_reg)USER_EINVAL;
            else {
                spin_lock(&sched);
                unsigned mask = --target->suspended ? 0 : claim_for(target);
                spin_unlock(&sched);
                nudge(mask);
                r[0] = 0;
            }
            break;
        }
        case SYS_RANDOM_READ: {
            if (r[1] > 256) {
                r[0] = (user_reg)USER_EINVAL;
                break;
            }
            uint32_t size = (uint32_t)r[1];
            if (!size) {
                r[0] = 0;
                break;
            }
            if (!vm_accessible(&p->space, r[0], size, VM_WRITE)) {
                r[0] = (user_reg)USER_EFAULT;
                break;
            }
            if (!random_ready) {
                r[0] = (user_reg)USER_ENODEV;
                break;
            }
            /* A seeded generator answers at once; seeding, and virtio's
             * reads, wait in the service worker. */
            unsigned char bytes[256];
            if (entropy_read_now(bytes, size) == size)
                r[0] = vm_copy_to_user(&p->space, r[0], bytes, size) ? (user_reg)size
                                                                     : (user_reg)USER_EFAULT;
            else t->state = T_SERVICE;
            volatile unsigned char *wipe = bytes;
            for (unsigned i = 0; i < sizeof(bytes); ++i) wipe[i] = 0;
            break;
        }
        case SYS_MEMORY_PROTECT:
        case SYS_MEMORY_UNMAP:
        case SYS_MEMORY_DISCARD: {
            uint32_t number = (uint32_t)r[SYSCALL_NUMBER];
            user_reg flags = number == SYS_MEMORY_PROTECT ? r[2] : 0;
            r[0] = !fits_u32(r[1]) || !fits_u32(flags)
                       ? (user_reg)USER_EINVAL
                       : (user_reg)memory_call(p, number, r[0], (uint32_t)r[1], (uint32_t)flags);
            break;
        }
        case SYS_AUDIO_OPEN:
        case SYS_AUDIO_WRITE:
        case SYS_AUDIO_PAUSE:
        case SYS_AUDIO_FLUSH:
        case SYS_AUDIO_STATUS:
        case SYS_AUDIO_CLOSE:
        case SYS_AUDIO_VOLUME: {
            uint32_t number = (uint32_t)r[SYSCALL_NUMBER];
            user_reg count = number == SYS_AUDIO_WRITE ? r[2] : 0;
            if (!fits_u32(r[0]))
                r[0] = (user_reg)(number == SYS_AUDIO_OPEN ? USER_EINVAL : USER_EBADF);
            else if (!fits_u32(count)) r[0] = (user_reg)USER_EINVAL;
            else
                r[0] = (user_reg)audio_call(p->pid, &p->space, number, (uint32_t)r[0], r[1],
                                            (uint32_t)count);
            break;
        }
        case SYS_SURFACE_PRESENT: {
            struct user_surface_frame frame;
            if (!vm_copy_from_user(&p->space, &frame, r[0], sizeof(frame))) {
                r[0] = (user_reg)USER_EFAULT;
                break;
            }
            int32_t result = page_host_surface_present(p->pid - 1, &p->space, p->surface,
                                                       &frame, p->test ? &p->test->preview : 0);
            if (result >= 0 && p->test) {
                ++p->test->result.frames;
                p->test->last_frame = time_us();
            }
            r[0] = (user_reg)result;
            break;
        }
        case SYS_SURFACE_KEYBOARD:
            r[0] = !fits_u32(r[0]) ? (user_reg)USER_EINVAL
                                   : (user_reg)page_host_surface_keyboard(p->pid - 1,
                                                                          (uint32_t)r[0]);
            break;
        case SYS_SURFACE_MULTITOUCH:
            r[0] = !fits_u32(r[0]) ? (user_reg)USER_EINVAL
                                   : (user_reg)page_host_surface_multitouch(p->pid - 1,
                                                                            (uint32_t)r[0]);
            break;
        case SYS_TERMINAL_WRITE:
            if (p->test) {
                r[0] = (user_reg)capture(p, r[0], r[1]);
                break;
            }
            r[0] = !fits_u32(r[1])
                       ? (user_reg)USER_EINVAL
                       : (user_reg)telnet_write(p->pid, &p->space, r[0], (uint32_t)r[1]);
            break;
        case SYS_TERMINAL_READ:
        case SYS_EVENT_READ: {
            if (!fits_u32(r[2])) {
                r[0] = (user_reg)USER_EINVAL;
                break;
            }
            int32_t count = input_read(p, r);
            uint32_t timeout = (uint32_t)r[2];
            if (count || !timeout || (p->test && r[SYSCALL_NUMBER] == SYS_TERMINAL_READ)) {
                r[0] = (user_reg)count;
                break;
            }
            /* event_step has the thread from here. */
            t->deadline = deadline_after(timeout);
            t->state = T_EVENT;
            ++p->event_waits;
            break;
        }
        case SYS_HAPTIC_TAP: r[0] = (user_reg)page_host_haptic_tap(p->pid - 1); break;
        case SYS_UPDATE:
            if (!p->app || (p->app != apps_update() && p->app != apps_shell()))
                r[0] = (user_reg)USER_ENOSYS;
            else if (!fits_u32(r[0]) || ((uint32_t)r[0] != USER_UPDATE_INFO && !fits_u32(r[2])))
                r[0] = (user_reg)USER_EINVAL;
            else if ((uint32_t)r[0] == USER_UPDATE_INFO)
                r[0] = (user_reg)system_update_info(&p->space, r[1]);
            else t->state = T_SERVICE;
            break;
        case SYS_BROWSER_COMMAND: {
            struct user_browser_command command;
            if (!vm_accessible(&p->space, r[0], sizeof(command), VM_WRITE)) {
                r[0] = (user_reg)USER_EFAULT;
                break;
            }
            if (!page_host_browser_command(p->pid - 1, &command)) {
                r[0] = 0;
                break;
            }
            r[0] = vm_copy_to_user(&p->space, r[0], &command, sizeof(command))
                       ? 1
                       : (user_reg)USER_EFAULT;
            break;
        }
        case SYS_BROWSER_OPEN: {
            struct user_browser_command command;
            if (!vm_copy_from_user(&p->space, &command, r[0], sizeof(command))) {
                r[0] = (user_reg)USER_EFAULT;
                break;
            }
            r[0] = (user_reg)page_host_browser_open(p->pid - 1, &command);
            break;
        }
        case SYS_CLIPBOARD_WRITE:
            r[0] = (user_reg)page_host_clipboard_write(p->pid - 1, &p->space, r[0], r[1]);
            break;
        case SYS_CLIPBOARD_READ:
            r[0] = (user_reg)page_host_clipboard_read(p->pid - 1, &p->space, r[0], r[1]);
            break;
        case SYS_GAMEPAD_READ: {
            /* The pads are the program's on screen alone, as other browsers
             * keep them from hidden pages. QEMU's machines have none. */
            struct user_gamepad pads[USER_GAMEPAD_MAX] = {0};
            uint32_t count = r[1] < USER_GAMEPAD_MAX ? (uint32_t)r[1] : USER_GAMEPAD_MAX;
            if (!page_host_on_screen(p->pid - 1)) count = 0;
#ifdef SOS2_DEVICE
            usb_gamepad_read(pads, count);
#endif
            r[0] = !count || vm_copy_to_user(&p->space, r[0], pads, count * sizeof(*pads))
                       ? (user_reg)count
                       : (user_reg)USER_EFAULT;
            break;
        }
        case SYS_BROWSER_NOTICE: {
            char text[USER_BROWSER_TITLE_MAX];
            if (!r[1] || r[1] > sizeof(text)) {
                r[0] = (user_reg)USER_EINVAL;
                break;
            }
            if (!vm_copy_from_user(&p->space, text, r[0], r[1])) {
                r[0] = (user_reg)USER_EFAULT;
                break;
            }
            r[0] = (user_reg)page_host_browser_notice(p->pid - 1, text, r[1]);
            break;
        }
        case SYS_BROWSER_STATE: {
            struct user_browser_state state;
            if (!vm_copy_from_user(&p->space, &state, r[0], sizeof(state))) {
                r[0] = (user_reg)USER_EFAULT;
                break;
            }
            r[0] = (user_reg)page_host_browser_state(p->pid - 1, &state);
            break;
        }
        case SYS_NET_INFO:
        case SYS_NET_OPEN:
        case SYS_NET_CLOSE:
        case SYS_NET_READ:
        case SYS_NET_WRITE:
        case SYS_NET_STATUS:
            r[0] = (user_reg)network_call(p->pid, &p->space, (uint32_t)r[SYSCALL_NUMBER], r[0],
                                          r[1], r[2]);
            break;
        case SYS_GPU:
            if (!fits_u32(r[0])) {
                r[0] = (user_reg)USER_EINVAL;
                break;
            }
            /* A wait for the GPU is a thread's own, not the service worker's,
             * which every process's file requests share. */
            if ((uint32_t)r[0] == USER_GPU_ADRENO_WAIT || (uint32_t)r[0] == USER_GPU_INTEL_WAIT) {
                uint32_t fence = 0;
                uint64_t deadline = 0;
                int result = gpu_client_wait(p->gpu, &p->space, r[1], &fence, &deadline);
                if (result == 1) {
                    t->state = T_GPU;
                    t->gpu_fence = fence;
                    t->deadline = deadline;
                    r[0] = 0;
                } else r[0] = (user_reg)result;
                break;
            }
            __attribute__((fallthrough));
        case SYS_FILE_OPEN:
        case SYS_FILE_CLOSE:
        case SYS_FILE_READ:
        case SYS_FILE_WRITE:
        case SYS_FILE_SIZE:
        case SYS_FILE_TRUNCATE:
        case SYS_FILE_SYNC:
        case SYS_FILE_NEXT:
        case SYS_PATH_INFO:
        case SYS_PATH_MKDIR:
        case SYS_PATH_REMOVE:
        case SYS_PATH_RENAME:
        case SYS_PATH_LOCK:
        case SYS_VOLUME_INFO: t->state = T_SERVICE; break;
        default: r[0] = (user_reg)USER_ENOSYS; break;
    }
}

/* The calls that need the process's other threads out of user mode first:
 * they take mappings away or change what they allow, which CPUs cache, or
 * take a thread's registers. New mappings need not: their entries go from
 * invalid to lazy, which no CPU caches, and a first touch fills one under
 * the space's lock. */
static bool needs_quiescence(const user_reg *r) {
    switch ((uint32_t)r[SYSCALL_NUMBER]) {
        case SYS_MEMORY_PROTECT:
        case SYS_MEMORY_UNMAP:
        case SYS_MEMORY_DISCARD:
        case SYS_THREAD_SUSPEND: return true;
        default: return false;
    }
}

/* Unlike a desktop close, cancellation can also catch a queued launch or a
 * partially loaded image. The normal service worker still owns teardown. */
static void end_run(struct app_run *run, unsigned reason) {
    struct process *p = run->child;
    if (!p || (!p->restart && p->state != RUNNABLE)) return;
    run->result.reason = reason;
    p->restart = false;
    set_state(p, EXITED);
    p->reap_pending = true;
}

static void stop(struct process *p) {
    if (p->owned) end_run(p->owned, USER_RUN_CANCELLED);
    if (p->terminal) telnet_closed(p->pid);
    else if (!p->test) page_host_closed(p->pid - 1);
    network_close_process(p->pid);
    audio_close_process(p->pid);
    p->reap_pending = true;
}

/* With the lock held: p's threads that wait for a CPU. */
static unsigned waiting_threads(const struct process *p) {
    if (p->state != RUNNABLE || p->quiescing) return 0;
    unsigned count = 0;
    for (unsigned i = 0; i < p->thread_end; ++i) {
        const struct thread *t = &p->threads[i];
        if (t->state == T_READY && !t->running_cpu && !t->suspended) ++count;
    }
    return count;
}

/* The calls that waited for p's threads to leave their CPUs, once none runs;
 * none starts while quiescing counts them. A service request of p's may be
 * waiting meanwhile: it touches p's memory only between the worker's yields,
 * through vm_copy_* walking the tables then, so a mapping changed here at
 * worst fails its copy (USER_EFAULT). A memory job's unmap ends here too. */
static void finish_quiescent(struct process *p) {
    if (!p->quiescing || p->state != RUNNABLE) return;
    spin_lock(&sched);
    unsigned busy = p->running_mask;
    spin_unlock(&sched);
    if (busy) return;
    unsigned finished = 0;
    for (unsigned i = 0; i < p->thread_end; ++i) {
        struct thread *t = &p->threads[i];
        if (t->state != T_QUIESCE) continue;
        ++finished;
        if (t->memory.finish) {
            t->state = T_READY;
            t->resume = true;
            vm_unmap_end(&p->space, t->memory.address, t->memory.count);
            lower_hints(p, t->memory.address);
            t->memory.finish = false;
            t->context.r[0] = 0;
            --p->memory_jobs;
            continue;
        }
        /* An earlier thread in this pass may have suspended t: defer t's call
         * back to T_CALL so p->quiescing drains and the suspender can run. */
        if (t->suspended) {
            spin_lock(&sched);
            t->state = T_CALL;
            ++p->calls;
            spin_unlock(&sched);
            continue;
        }
        /* Ready, unless its call says other, with the rest of its slice. */
        t->state = T_READY;
        t->resume = true;
        current = p;
        current_thread = t;
        syscall(p);
        current = 0;
        current_thread = 0;
    }
    spin_lock(&sched);
    p->quiescing -= finished;
    unsigned mask = claim_idle(waiting_threads(p));
    spin_unlock(&sched);
    nudge(mask);
}

/* One slice of an unmapping. Its last step frees the tables it emptied,
 * which needs the process quiescent (vm_unmap_end). */
static void memory_slice(struct process *p, struct thread *t) {
    struct memory_job *job = &t->memory;
    unsigned end = job->count;
    if (end - job->done > MEMORY_SLICE_PAGES) end = job->done + MEMORY_SLICE_PAGES;
    for (; job->done < end; ++job->done)
        vm_unmap_page(&p->space, job->address + (user_ptr)job->done * PAGE_SIZE);
    if (job->done < job->count) return;
    job->finish = true;
    spin_lock(&sched);
    t->state = T_QUIESCE;
    ++p->quiescing;
    spin_unlock(&sched);
}

/* A slice of each job a turn. A process that stopped keeps its job's
 * half-done entries for vm_destroy. */
static void memory_step(void) {
    for (struct process *p = processes; p; p = p->next) {
        if (!p->memory_jobs || p->state != RUNNABLE) continue;
        for (unsigned i = 0; i < p->thread_end; ++i)
            if (p->threads[i].state == T_MEMORY && !p->threads[i].suspended)
                memory_slice(p, &p->threads[i]);
    }
}

static void service_work(void *argument) {
    struct process *p = argument;
    if (io_thread) {
        user_reg *r = io_thread->context.r;
        if (r[SYSCALL_NUMBER] == SYS_RANDOM_READ) {
            unsigned char bytes[256];
            size_t n = entropy_read(bytes, (uint32_t)r[1]);
            if (!n) {
                random_ready = entropy_available();
                page_host_entropy_status(random_ready, entropy_error());
            }
            r[0] = n ? (vm_copy_to_user(&p->space, r[0], bytes, n) ? (user_reg)n
                                                                   : (user_reg)USER_EFAULT)
                     : (user_reg)(random_ready ? USER_EAGAIN : USER_ENODEV);
            volatile unsigned char *wipe = bytes;
            for (unsigned i = 0; i < sizeof(bytes); ++i) wipe[i] = 0;
        } else if (r[SYSCALL_NUMBER] == SYS_GPU)
            r[0] = (user_reg)gpu_client_call(&p->gpu, &p->space, (uint32_t)r[0], r[1]);
        else if (r[SYSCALL_NUMBER] == SYS_UPDATE)
            r[0] = (user_reg)system_update_call(p->pid, &p->space, (uint32_t)r[0], r[1],
                                                (uint32_t)r[2]);
        else
            r[0] = (user_reg)fs_call(&p->files, &p->space, (uint32_t)r[SYSCALL_NUMBER], r[0], r[1],
                                     r[2], r[3]);
        make_ready(io_thread);
        return;
    }
    /* Close may yield on a durable flush. Keep the address space and handles
     * alive until the outstanding operation and cleanup have both finished. */
    if (p->owned) {
        struct app_run *run = p->owned;
        p->owned = 0;
        userdata_app_discard(&p->files, &run->request);
        if (run->child) run->orphan = true;
        else release_run(run);
    }
    gpu_client_close(&p->gpu);
    fs_space_close(&p->files);
    vm_destroy(&p->space);
    system_update_release(p->pid);
    p->reap_pending = false;
    if (p->restart) {
        if (!spawn(p, p->pid, p->app)) {
            /* A Close or a park during the load already took the slot: no
             * error then. spawn starts with restart clear; a reopen or a
             * resume during the load sets it again, and the page starts
             * afresh on the next turn. */
            if (p->state != RUNNABLE && p->restart) {
                p->reap_pending = true;
                return;
            }
            bool closed = p->state != RUNNABLE;
            set_state(p, FAULTED);
            p->restart = false;
            if (p->test) {
                if (!closed) p->test->result.reason = USER_RUN_LOAD_FAILED;
            } else if (p->terminal) telnet_closed(p->pid);
            else if (!closed) page_host_start_failed(p->pid - 1);
        } else if (p->state == RUNNABLE) {
            return;
        } else {
            /* Close during loading leaves a partial process for a later turn. */
            p->reap_pending = true;
            return;
        }
    }
    if (p->parked) return;
    const struct app *app = p->app;
    if (p->test) {
        struct app_run *run = p->test;
        /* Even a process that exits immediately after presenting has a
         * readable last frame until its owner collects the result. */
        run->child = 0;
        if (run->orphan) release_run(run);
    }
    remove_process(p);
    if (app && app->changed) userdata_app_closed(app);
    unsigned held = gpu_client_kept_pages() + network_held_pages() + apps_held_pages() +
                    page_host_held_pages();
    if (!processes && pages_available() + held != baseline_pages) panic("process page leak");
}

static bool clock_turn;

static bool background_pending(void) {
    return system_update_pending() || battery_pending() || audio_service_pending() ||
           system_clock_pending() || network_service_pending();
}

static void background_work(void *unused) {
    (void)unused;
    if (system_update_pending()) {
        system_update_service();
        return;
    }
    if (battery_pending()) {
        battery_service(0);
        return;
    }
    if (audio_service_pending()) {
        audio_service();
        return;
    }
    if (system_clock_pending() && (clock_turn || !network_service_pending())) {
        clock_turn = false;
        system_clock_service(0);
    } else {
        clock_turn = true;
        network_service_work(0);
    }
}

static void service_step(void) {
    if (!kernel_io_busy()) {
        io_owner = 0;
        io_thread = 0;
        bool background = background_pending();
        /* Choose the background turn before advancing either process cursor.
         * Selecting then discarding a process skips the same busy page forever
         * when both page queues and the background queue stay ready. */
        if (background && background_turn) {
            background_turn = false;
            kernel_io_start(background_work, 0);
        } else {
            unsigned count = 0;
            for (struct process *p = processes; p; p = p->next) ++count;
            for (unsigned checked = 0; checked < count; ++checked) {
                struct process *p = next_io ? next_io : processes;
                next_io = p->next ? p->next : processes;
                /* A request runs beside the process's other threads, which
                 * never wait for it (finish_quiescent). Teardown waits for
                 * every thread to leave its CPU. */
                if (p->reap_pending) {
                    spin_lock(&sched);
                    unsigned busy = p->running_mask;
                    spin_unlock(&sched);
                    if (busy) continue;
                    io_owner = p;
                    break;
                }
                if (p->state != RUNNABLE) continue;
                /* thread_end only grows, so the cursor stays below it. */
                unsigned end = p->thread_end;
                for (unsigned i = 0; i < end; ++i) {
                    unsigned index = (p->next_service_thread + i) % end;
                    if (p->threads[index].state == T_SERVICE && !p->threads[index].suspended) {
                        io_thread = &p->threads[index];
                        io_owner = p;
                        p->next_service_thread = (index + 1) % end;
                        break;
                    }
                }
                if (io_owner) break;
            }
            if (io_owner) {
                background_turn = true;
                kernel_io_start(service_work, io_owner);
            } else if (background) {
                background_turn = false;
                kernel_io_start(background_work, 0);
            }
        }
    }
    kernel_io_step();
    if (!kernel_io_busy()) {
        io_owner = 0;
        io_thread = 0;
    }
}

static int32_t open_slot(const struct app *app, bool terminal, struct app_run *test) {
    /* Only SYS_BROWSER_OPEN and Shell's test run can open a slot in a syscall. */
    if (current && !test && (app || terminal)) return USER_EBUSY;
    unsigned pid = 1;
    struct process **link = &processes;
    while (*link && (*link)->pid == pid) {
        ++pid;
        link = &(*link)->next;
    }
    if (pid > INT32_MAX - 1000) return USER_ENOMEM;
    /* CPU-only: dispatch scans these records on every pass, so keep them cached. */
    struct process *p = vm_cpu_alloc(PROCESS_PAGES);
    if (!p) return USER_ENOMEM;
    if (!terminal && !test && !page_host_opened(pid - 1, app)) {
        vm_cpu_free(p, PROCESS_PAGES);
        return USER_ENOMEM;
    }
    *p = (struct process){.next = *link,
                          .pid = pid,
                          .state = EXITED,
                          .restart = true,
                          .reap_pending = true,
                          .terminal = terminal,
                          .test = test,
                          .app = app};
    if (test) test->child = p;
    spin_lock(&sched);
    *link = p;
    spin_unlock(&sched);
    return (int32_t)pid - 1;
}

static int32_t start_run(struct process *p, struct app_run *run, user_ptr address) {
    struct user_run_request *req = &run->request;
    if (!vm_copy_from_user(&p->space, req, address, sizeof(*req))) return USER_EFAULT;
    if (req->size > sizeof(req->input) || !app_id_valid(req->id) ||
        req->file[0] != '.' || req->file[7]) return USER_EINVAL;
    for (unsigned i = 1; i < 7; ++i) {
        char c = req->file[i];
        if (!(c >= '0' && c <= '9') && !(c >= 'A' && c <= 'Z') && !(c >= 'a' && c <= 'z'))
            return USER_EINVAL;
    }
    const struct app *app = apps_find(req->id);
    if (!app || app->system) return USER_ENOENT;
    return open_slot(app, false, run);
}

/* No desktop slot, focus change, shortcut handling or device side effects.
 * Latch the app's choice of pointer vs raw contact at the start of a drag. */
static int32_t run_input(struct app_run *run, struct user_event event) {
    if (!run->interactive || !run->child || run->child->state != RUNNABLE || !run->deadline)
        return USER_ESRCH;
    if (run->queued == RUN_EVENTS) return USER_EAGAIN;
    if (event.delta_x || event.delta_y || event.flags > USER_EVENT_DOWN) return USER_EINVAL;
    if (event.type == USER_EVENT_KEY) {
        if (!event.code || event.code > 255 || event.x || event.y ||
            (event.modifiers & ~(USER_KEY_SHIFT | USER_KEY_CTRL | USER_KEY_ALT | USER_KEY_META)))
            return USER_EINVAL;
    } else if (event.type == USER_EVENT_POINTER) {
        bool press = event.code == 1;
        if ((unsigned)event.x >= page_host_surface_width() || (unsigned)event.y >= USER_SURFACE_HEIGHT ||
            event.modifiers || event.code > 2 || press == run->touching ||
            event.flags != (event.code == 2 ? 0u : USER_EVENT_DOWN)) return USER_EINVAL;
        if (press) run->raw = run->multitouch;
        run->touching = event.code != 2;
        if (run->raw) {
            event.type = USER_EVENT_TOUCH;
            if (press) event.flags |= USER_EVENT_TOUCH_BEGIN;
            event.code = 0;
        }
    } else return USER_EINVAL;
    run->events[(run->delivered + run->queued) % RUN_EVENTS] = event;
    ++run->queued;
    return 0;
}

static int32_t run_call(struct process *p, user_reg op, user_ptr address) {
    if (!p->app || p->app != apps_shell()) return USER_ENOSYS;
    struct app_run *run = p->owned;
    if (op == USER_RUN_START || op == USER_RUN_START_UI) {
        if (run) return USER_EBUSY;
        run = vm_cpu_alloc(RUN_PAGES);
        if (!run) return USER_ENOMEM;
        memset(run, 0, sizeof(*run));
        run->interactive = op == USER_RUN_START_UI;
        int32_t slot = start_run(p, run, address);
        if (slot < 0) {
            vm_cpu_free(run, RUN_PAGES);
            return slot;
        }
        p->owned = run;
        return 0;
    }
    if (!run) return USER_ESRCH;
    if (op == USER_RUN_STATE) {
        struct user_run_state state = {
            .width = page_host_surface_width(), .height = USER_SURFACE_HEIGHT,
            .frames = run->result.frames, .delivered = run->delivered,
            .running = run->deadline && run->child && run->child->state == RUNNABLE
        };
        if (run->deadline)
            state.elapsed_ms = (uint32_t)((time_us() - (run->deadline - USER_RUN_TIMEOUT_US)) / 1000);
        if (!vm_copy_to_user(&p->space, address, &state, sizeof(state))) return USER_EFAULT;
        return !run->child;
    }
    if (op == USER_RUN_INPUT) {
        struct user_event event;
        if (!vm_copy_from_user(&p->space, &event, address, sizeof(event))) return USER_EFAULT;
        return run_input(run, event);
    }
    if (op == USER_RUN_SCREEN) {
        int32_t rc = page_host_preview_copy(run->preview, &p->space, address);
        return rc < 0 ? rc : (int32_t)run->result.frames;
    }
    if (op == USER_RUN_CANCEL) {
        end_run(run, USER_RUN_CANCELLED);
        return 0;
    }
    if (op != USER_RUN_POLL) return USER_EINVAL;
    if (run->child) return 0;
    /* Copy the tail in chronological order. A bad destination leaves the
     * result intact for another POLL. */
    size_t prefix = sizeof(run->result) - USER_RUN_TAIL;
    const char *tail = run->result.output + USER_RUN_OUTPUT_MAX - USER_RUN_TAIL;
    unsigned first = USER_RUN_TAIL - run->tail;
    if (address > (user_ptr)-1 - (sizeof(run->result) - 1) ||
        !vm_copy_to_user(&p->space, address, &run->result, prefix) ||
        !vm_copy_to_user(&p->space, address + prefix, tail + run->tail, first) ||
        !vm_copy_to_user(&p->space, address + prefix + first, tail, run->tail)) return USER_EFAULT;
    p->owned = 0;
    release_run(run);
    return 1;
}

int32_t process_web_open(void) {
    if (!random_ready || !runtime_file_find(browser_program)) return USER_ENODEV;
    return open_slot(0, false, 0);
}

int32_t process_app_open(const struct app *app) { return app ? open_slot(app, false, 0) : USER_ENODEV; }

int32_t process_terminal_open(void) {
    const struct app *shell = apps_shell();
    return shell ? open_slot(shell, true, 0) : USER_ENODEV;
}

bool process_app_running(const struct app *app) {
    for (struct process *p = processes; p; p = p->next)
        if (p->app == app) return true;
    return false;
}

int32_t process_web_control(unsigned slot, bool restart) {
    if (current) return USER_EBUSY;
    struct process *p = process_for(slot);
    if (!p || p->test) return USER_ENODEV;
    if (restart && !p->app && (!random_ready || !runtime_file_find(browser_program)))
        return USER_ENODEV;
    stop(p);
    set_state(p, EXITED);
    p->parked = false;
    p->restart = restart;
    if (restart && !page_host_opened(slot, p->app)) {
        p->restart = false;
        return USER_ENOMEM;
    }
    return 0;
}

int32_t process_web_park(unsigned slot) {
    if (current) return USER_EBUSY;
    struct process *p = process_for(slot);
    if (!p || p->app || p->parked || p->state != RUNNABLE) return USER_ENODEV;
    network_close_process(p->pid);
    audio_close_process(p->pid);
    set_state(p, EXITED);
    p->restart = false;
    p->parked = p->reap_pending = true;
    return 0;
}

int32_t process_web_resume(unsigned slot) {
    if (current) return USER_EBUSY;
    struct process *p = process_for(slot);
    if (!p || !p->parked) return USER_ENODEV;
    if (!random_ready || !runtime_file_find(browser_program)) return USER_ENODEV;
    if (!page_host_opened(slot, 0)) return USER_ENOMEM;
    /* The reaper, its releases already done, starts the page (spawn clears
     * parked), even if it is still reclaiming the parked process. */
    p->parked = false;
    p->restart = p->reap_pending = true;
    return 0;
}

bool process_playing(unsigned slot) {
    struct process *p = process_for(slot);
    return p && audio_process_playing(p->pid);
}

bool process_reclaiming(void) {
    /* vm_destroy clears the space once it has freed every page. */
    for (struct process *p = processes; p; p = p->next)
        if (p->reap_pending && p->space.mapped_pages) return true;
    return false;
}

/* A sleep or a timed wait that has ended makes its thread ready, with the
 * lock held. An untimed wait's deadline never comes. */
static void expire(struct thread *t, uint64_t now) {
    if (now < t->deadline) return;
    if (t->state == T_SLEEP) t->state = T_READY;
    else if (t->state == T_WAIT) {
        t->context.r[0] = (user_reg)USER_ETIMEDOUT;
        t->state = T_READY;
    }
}

/* The thread of p to run next: one still within the slice a call for CPU 0
 * interrupted first, then any ready one, from where the last one was found.
 * A sleep or a timed wait that has ended makes its thread ready here too,
 * between CPU 0's turns (wake_expired). With the lock held. */
static struct thread *next_ready(struct process *p, uint64_t now) {
    unsigned found = p->thread_end;
    for (unsigned attempt = 0; attempt < p->thread_end; ++attempt) {
        unsigned index = p->next_thread + attempt;
        if (index >= p->thread_end) index -= p->thread_end;
        struct thread *t = &p->threads[index];
        if (t->running_cpu) continue;
        expire(t, now);
        if (t->state != T_READY || t->suspended) continue;
        if (found == p->thread_end) found = index;
        if (t->resume && now < t->slice_deadline) {
            found = index;
            break;
        }
    }
    if (found == p->thread_end) return 0;
    p->next_thread = found + 1 < p->thread_end ? found + 1 : 0;
    return &p->threads[found];
}

/* Takes a ready thread for the CPU, with the lock held: processes in turn.
 * Their threads run together, one whose call waits for CPU 0 or a service
 * aside, until a mapping change or a suspension needs the whole address
 * space quiescent. No thread runs twice: running_cpu. */
static bool pick(unsigned cpu, struct cpu_slice *slice) {
    if (frozen) return false;
    uint64_t now = time_us();
    struct process *first = next_process ? next_process : processes, *following = first;
    if (!first) return false;
    do {
        struct process *p = following;
        following = p->next ? p->next : processes;
        if (p->state != RUNNABLE || p->quiescing) continue;
        struct thread *t = next_ready(p, now);
        if (!t) continue;
        next_process = following;
        if (!t->resume || now >= t->slice_deadline) t->slice_deadline = now + SLICE_US;
        t->resume = false;
        t->running_cpu = cpu + 1;
        t->last_cpu = cpu;
        p->running_mask |= 1u << cpu;
        running[cpu].process = p;
        running[cpu].thread = t;
        slice->space = &p->space;
        slice->budget = (uint32_t)(t->slice_deadline - now);
        return true;
    } while (following != first);
    return false;
}

/* The picked thread is the CPU's: its registers need no lock. */
static void load_slice(unsigned cpu, struct cpu_slice *slice) {
    const struct thread *t = running[cpu].thread;
    slice->context = t->context;
    slice->runtime = t->runtime;
}

bool process_slice_begin(unsigned cpu, struct cpu_slice *slice) {
    spin_lock(&sched);
    bool found = pick(cpu, slice);
    if (found) idle_cpus &= ~(1u << cpu);
    else if (cpu) idle_cpus |= 1u << cpu;
    spin_unlock(&sched);
    if (found) load_slice(cpu, slice);
    return found;
}

/* The thread's registers leave the CPU: those of its trap, and the others
 * (its runtime), which the CPU still held, since the kernel uses none of
 * them. */
static void save(struct thread *t, struct cpu_slice *slice) {
    user_runtime_save(&slice->runtime);
    t->context = slice->trap.context;
    t->runtime = slice->runtime;
}

/* The user time the CPU has run p's thread since it last told: to the
 * process's and the system's counts, with the lock held. */
static void settle_time(unsigned cpu, struct process *p) {
    p->cpu_us += running[cpu].us;
    user_us += running[cpu].us;
    running[cpu].us = 0;
}

/* The CPU gives its thread up, with the lock held, the registers saved and
 * the process's space left: from here another CPU may take the thread, and
 * CPU 0 may find the process quiescent. */
static void park(unsigned cpu, struct process *p, struct thread *t) {
    t->running_cpu = 0;
    p->running_mask &= ~(1u << cpu);
    settle_time(cpu, p);
    running[cpu].process = 0;
    running[cpu].thread = 0;
}

static void block(unsigned cpu, struct process *p, struct thread *t, enum thread_state state) {
    vm_leave();
    t->state = state;
    park(cpu, p, t);
}

/* What a trap makes of its thread. */
enum outcome {
    GO_ON,   /* It runs on, if its slice lasts */
    PARK,    /* Ready, for any CPU */
    BLOCKED, /* Its call parked it, and holds the lock */
    KERNEL,  /* A call for CPU 0 */
    FATAL    /* A trap that ends the process, which CPU 0 does */
};

/* The calls a thread's own CPU handles: those about the thread, its
 * process's memory and its threads' waits, which touch no device and no
 * other process. The registers are the slice's trap. */
static enum outcome local_call(unsigned cpu, struct process *p, struct thread *t,
                               struct cpu_slice *slice) {
    user_reg *r = slice->trap.context.r;
    if (!fits_u32(r[SYSCALL_NUMBER])) return KERNEL;
    uint32_t number = (uint32_t)r[SYSCALL_NUMBER];
    switch (number) {
        case SYS_THREAD_SLEEP: {
            if (r[0] > 1000000) {
                r[0] = (user_reg)USER_EINVAL;
                return GO_ON;
            }
            uint32_t us = (uint32_t)r[0];
            r[0] = 0;
            if (!us) return PARK; /* a yield: ready, behind the others */
            save(t, slice);
            spin_lock(&sched);
            t->deadline = time_us() + us;
            block(cpu, p, t, T_SLEEP);
            return BLOCKED;
        }
        case SYS_THREAD_TLS:
            /* r[1], if set, is the thread's completion word, as a created
             * thread's: the first thread's comes this way. */
            if ((r[0] && !vm_accessible(&p->space, r[0], 4, VM_READ)) ||
                (r[1] && ((r[1] & 3) || !vm_accessible(&p->space, r[1], 4, VM_WRITE))))
                r[0] = (user_reg)USER_EFAULT;
            else {
                /* The CPU holds the thread's runtime: out, changed, in. */
                user_runtime_save(&slice->runtime);
                slice->runtime.thread_pointer = t->runtime.thread_pointer = r[0];
                user_runtime_restore(&slice->runtime);
                if (r[1]) t->completion = r[1];
                r[0] = 0;
            }
            return GO_ON;
        case SYS_THREAD_WAIT:
        case SYS_THREAD_WAKE: {
            if (!fits_u32(r[1]) || (number == SYS_THREAD_WAIT && !fits_u32(r[2]))) {
                r[0] = (user_reg)USER_EINVAL;
                return GO_ON;
            }
            user_ptr address = r[0];
            uint32_t expected = (uint32_t)r[1], timeout = (uint32_t)r[2];
            const uint32_t *word = (const uint32_t *)vm_resolve(&p->space, address, VM_READ);
            if ((address & 3) || !word) {
                r[0] = (user_reg)USER_EFAULT;
                return GO_ON;
            }
            if (number == SYS_THREAD_WAKE) {
                unsigned mask;
                spin_lock(&sched);
                unsigned woken = wake_word(p, address, expected, &mask);
                spin_unlock(&sched);
                nudge(mask);
                r[0] = woken;
                return GO_ON;
            }
            /* A wait that would not block needs neither the lock nor the
             * registers saved: any value the word has during the call is an
             * answer. */
            uint32_t value = __atomic_load_n(word, __ATOMIC_RELAXED);
            if (value != expected || !timeout) {
                r[0] = (user_reg)(value != expected ? USER_EAGAIN : USER_ETIMEDOUT);
                return GO_ON;
            }
            /* The word is read under the lock that a waker, having changed
             * it, takes to look for waiting threads: either this sees the
             * change, or the waker sees the thread. The page stays while
             * the thread is on its CPU (needs_quiescence). */
            save(t, slice);
            spin_lock(&sched);
            if (__atomic_load_n(word, __ATOMIC_RELAXED) != expected) {
                spin_unlock(&sched);
                r[0] = (user_reg)USER_EAGAIN;
                return GO_ON;
            }
            t->context.r[0] = 0;
            t->wait_address = address;
            t->wait_epoch = vm_epoch();
            t->deadline = deadline_after(timeout);
            block(cpu, p, t, T_WAIT);
            return BLOCKED;
        }
        case SYS_CLOCK_READ: {
            if (r[0] > USER_CLOCK_THREAD) {
                r[0] = (user_reg)USER_EINVAL;
                return GO_ON;
            }
            uint32_t clock = (uint32_t)r[0];
            uint64_t value = time_us();
            if (clock == USER_CLOCK_REALTIME) {
                if (!system_clock_read(&value)) {
                    r[0] = (user_reg)USER_ENODEV;
                    return GO_ON;
                }
            } else if (clock == USER_CLOCK_PROCESS) {
                /* With this thread's time so far; its siblings' on other
                 * CPUs since they last parked comes when they do. */
                spin_lock(&sched);
                settle_time(cpu, p);
                value = p->cpu_us;
                spin_unlock(&sched);
            } else if (clock == USER_CLOCK_THREAD) value = t->cpu_us;
            r[0] = vm_copy_to_user(&p->space, r[1], &value, 8) ? 0 : (user_reg)USER_EFAULT;
            return GO_ON;
        }
        case SYS_MEMORY_MAP:
            r[0] = !fits_u32(r[2]) || !fits_u32(r[3])
                       ? (user_reg)USER_EINVAL
                       : (user_reg)memory_map(p, r[0], r[1], (uint32_t)r[2], (uint32_t)r[3]);
            return GO_ON;
        case SYS_MEMORY_CHECK:
            r[0] = !fits_u32(r[1])
                       ? (user_reg)USER_EINVAL
                       : (user_reg)memory_call(p, number, r[0], (uint32_t)r[1], 0);
            return GO_ON;
        case SYS_MEMORY_INFO: {
            unsigned mapped = p->space.mapped_pages;
            unsigned available = mapped < USER_MEMORY_QUOTA ? USER_MEMORY_QUOTA - mapped : 0;
            if (available > pages_available()) available = pages_available();
            struct user_memory_info info = {PAGE_SIZE, mapped, p->peak_pages, USER_MEMORY_QUOTA,
                                            available};
            r[0] =
                vm_copy_to_user(&p->space, r[0], &info, sizeof(info)) ? 0 : (user_reg)USER_EFAULT;
            return GO_ON;
        }
        default: return KERNEL;
    }
}

enum cpu_next process_slice_end(unsigned cpu, struct cpu_slice *slice, bool chain) {
    struct process *p = running[cpu].process;
    struct thread *t = running[cpu].thread;
    if (!p || !t || t->running_cpu != cpu + 1) panic("CPU slice ownership corrupt");
    const struct cpu_trap *trap = &slice->trap;
    t->cpu_us += slice->elapsed;
    running[cpu].us += slice->elapsed;
    /* Close cancels a thread's call with its process; the timer (6) only
     * ends the slice; the first touch of a lazy page takes it. */
    enum outcome outcome = PARK;
    if (p->state == RUNNABLE) {
        if (trap->vector == 2) outcome = local_call(cpu, p, t, slice);
        else if (arch_trap_unmapped(trap) && vm_fault(&p->space, trap->address)) outcome = GO_ON;
        else if (trap->vector != 6) outcome = FATAL;
    }
    if (outcome == GO_ON) {
        if (p->space.mapped_pages > p->peak_pages) p->peak_pages = p->space.mapped_pages;
        /* On within its slice, unless CPU 0 waits for the process's threads
         * to stop (finish_quiescent) or has stopped it. The slice's timer
         * runs on meanwhile: a slice that ended during the call ends at the
         * thread's next instruction. */
        if (slice->now < t->slice_deadline && !p->quiescing && p->state == RUNNABLE && !frozen)
            return CPU_NEXT_SAME;
    }
    if (outcome != BLOCKED) {
        save(t, slice);
        vm_leave();
        spin_lock(&sched);
        if ((outcome == KERNEL || outcome == FATAL) && p->state == RUNNABLE) {
            t->state = T_CALL;
            t->fault = outcome == FATAL ? (uint32_t)trap->vector : 0;
            if (t->fault == 3 || t->fault == 4) t->fault_address = trap->address;
            ++p->calls;
        }
        /* A thread stopped within its slice has the rest of it first. */
        t->resume = outcome == GO_ON;
        park(cpu, p, t);
    }
    bool next = chain && pick(cpu, slice);
    /* Another CPU may take the thread this one leaves ready. */
    unsigned mask = t->state == T_READY && running[cpu].thread != t ? claim_idle(1) : 0;
    if (!next && cpu) idle_cpus |= 1u << cpu;
    spin_unlock(&sched);
    nudge(mask);
    if (!next) return CPU_NEXT_NONE;
    load_slice(cpu, slice);
    return CPU_NEXT_THREAD;
}

/* A thread's trap that its CPU left for CPU 0. A thread whose process the
 * trap ends is done. */
static void kernel_call(struct process *p, struct thread *t) {
    if (t->fault) {
        if (p->test) {
            struct user_run_result *out = &p->test->result;
            out->reason = USER_RUN_FAULT;
            out->pc = t->context.pc;
            out->vector = t->fault;
            out->address = t->fault_address;
        }
        t->state = T_DONE;
        set_state(p, FAULTED);
        stop(p);
        return;
    }
    if (needs_quiescence(t->context.r)) {
        spin_lock(&sched);
        t->state = T_QUIESCE;
        ++p->quiescing;
        spin_unlock(&sched);
        finish_quiescent(p);
        return;
    }
    current = p;
    current_thread = t;
    syscall(p);
    current = 0;
    current_thread = 0;
    if (p->state != RUNNABLE) {
        t->state = T_DONE;
        stop(p);
    } else if (t->state == T_CALL) {
        t->resume = true;
        make_ready(t);
    }
}

/* A turn of the loop is 20-40 us, and a thread whose call needs CPU 0 waits
 * for it: the loop comes here between its other work (process_turnaround). */
static void kernel_calls(void) {
    for (struct process *p = processes; p; p = p->next) {
        if (!p->calls) continue;
        for (unsigned i = 0; i < p->thread_end; ++i) {
            struct thread *t = &p->threads[i];
            if (t->state != T_CALL || (t->suspended && !t->fault)) continue;
            spin_lock(&sched);
            bool take = t->state == T_CALL && (!t->suspended || t->fault);
            if (take) {
                --p->calls;
                /* Its process has stopped since: the call goes with it. */
                if (p->state != RUNNABLE) {
                    t->state = T_DONE;
                    take = false;
                }
            }
            spin_unlock(&sched);
            if (take) kernel_call(p, t);
        }
    }
}

/* Threads waiting for desktop events or terminal input. */
static void event_step(void) {
    for (struct process *p = processes; p; p = p->next) {
        struct app_run *run = p->test;
        if (run && p->state == RUNNABLE && run->deadline && loop_time_us() >= run->deadline) {
            bool active = run->result.frames && (p->event_waits ||
                          (run->result.frames > 1 && run->last_frame + 500000 >= run->deadline));
            end_run(run, active ? USER_RUN_GRAPHICS : USER_RUN_TIMEOUT);
            continue;
        }
        if (!p->event_waits || p->state != RUNNABLE) continue;
        for (unsigned i = 0; i < p->thread_end; ++i) {
            struct thread *t = &p->threads[i];
            if (t->state != T_EVENT || t->suspended) continue;
            user_reg *r = t->context.r;
            int32_t count = input_read(p, r);
            if (!count && loop_time_us() < t->deadline) continue;
            r[0] = (user_reg)count;
            --p->event_waits;
            make_ready(t);
        }
    }
}

/* Sleeps and waits that have ended make their threads ready, with the lock
 * held. A waiting thread's word was mapped when it began to wait; only a
 * mapping change since (vm_epoch) can have removed it, so the table walk
 * that checks it happens only then. Returns the threads waiting for a CPU. */
static unsigned wake_expired(struct process *p, uint64_t now, uint64_t epoch) {
    unsigned waiting = 0;
    for (unsigned i = 0; i < p->thread_end; ++i) {
        struct thread *t = &p->threads[i];
        if (t->running_cpu) continue;
        if (t->state == T_GPU) {
            if (gpu_client_passed(p->gpu, t->gpu_fence)) t->context.r[0] = 0;
            else if (now >= t->deadline) t->context.r[0] = (user_reg)USER_ETIMEDOUT;
            else continue;
            t->state = T_READY;
        } else if (t->state == T_WAIT && t->wait_epoch != epoch &&
                   !vm_allows(&p->space, t->wait_address, VM_READ)) {
            t->context.r[0] = (user_reg)USER_EFAULT;
            t->state = T_READY;
        } else {
            if (t->state == T_WAIT) t->wait_epoch = epoch;
            expire(t, now);
        }
        if (t->state == T_READY && !t->suspended) ++waiting;
    }
    return p->quiescing ? 0 : waiting;
}

/* CPU 0's turn at the scheduler: the waits that ended, and a nudge for an
 * idle CPU for each thread that waits for one, whatever made it ready.
 * While every CPU is busy, each finds its next thread by itself, and this
 * looks once a millisecond. */
static void schedule(void) {
    static uint64_t last;
    if (!processes) return;
    uint64_t now = time_us();
    if (smp_online() != 1 && !idle_cpus && now - last < 1000) return;
    last = now;
    uint64_t epoch = vm_epoch();
    unsigned mask = 0;
    for (struct process *p = processes; p; p = p->next) {
        if (p->state != RUNNABLE) continue;
        spin_lock(&sched);
        unsigned waiting = wake_expired(p, now, epoch);
        if (waiting && !frozen) mask |= claim_idle(waiting);
        user_us_seen = user_us;
        spin_unlock(&sched);
    }
    nudge(mask);
}

uint64_t process_user_us(void) { return user_us_seen; }

uint64_t process_cpu_us(void) {
    spin_lock(&sched);
    uint64_t total = user_us;
    user_us_seen = total;
    spin_unlock(&sched);
    return total;
}

unsigned process_cpu_count(void) { return thread_cpus(); }

bool process_active(void) {
    for (struct process *p = processes; p; p = p->next)
        if (!p->parked || p->reap_pending) return true;
    return false;
}

/* A thread on another CPU can leave a call for CPU 0 at any time. Keep
 * polling while one runs, while a kernel job can advance, or while a GPU
 * fence needs checking. Otherwise sleep up to the next thread deadline or
 * device poll, whichever comes first. Without the lock: a process none of
 * whose threads runs changes only here, on CPU 0, and one that starts
 * meanwhile had a ready thread or a deadline that this saw. */
uint32_t process_idle_us(uint32_t poll_us) {
    if (kernel_io_busy()) return 0;
    uint64_t deadline = UINT64_MAX;
    for (struct process *p = processes; p; p = p->next) {
        spin_lock(&sched);
        bool busy = p->running_mask || p->reap_pending;
        bool runnable = p->state == RUNNABLE;
        if (!busy && runnable) {
            if (p->test && p->test->deadline && p->test->deadline < deadline)
                deadline = p->test->deadline;
            for (unsigned i = 0; i < p->thread_end; ++i) {
                struct thread *t = &p->threads[i];
                if (t->state == T_SLEEP || t->state == T_WAIT) {
                    if (t->deadline < deadline) deadline = t->deadline;
                } else if (t->state == T_EVENT) {
                    if (!t->suspended) {
                        if (p->terminal ? telnet_pending() : page_host_event_pending(p->pid - 1)) {
                            busy = true;
                            break;
                        }
                        if (t->deadline < deadline) deadline = t->deadline;
                    }
                } else if (t->state != T_UNUSED && t->state != T_DONE &&
                           !(t->suspended && (t->state == T_READY ||
                                              (t->state == T_CALL && !t->fault) ||
                                              t->state == T_SERVICE || t->state == T_MEMORY))) {
                    busy = true;
                    break;
                }
            }
        }
        spin_unlock(&sched);
        if (busy) return 0;
    }
    if (background_pending()) return 0;
    uint64_t now = time_us();
    uint64_t network = network_poll_deadline(now);
    if (network < deadline) deadline = network;
    if (now >= deadline) return 0;
    return deadline - now < poll_us ? (uint32_t)(deadline - now) : poll_us;
}

/* Standby: no user thread starts a slice; running slices end within 5 ms.
 * Kernel services, including I/O already submitted, keep running. */
void process_freeze(bool freeze) {
    spin_lock(&sched);
    frozen = freeze;
    spin_unlock(&sched);
}

void process_turnaround(void) {
    kernel_calls();
    for (struct process *p = processes; p; p = p->next) finish_quiescent(p);
}

void process_step(void) {
    process_turnaround();
    event_step();
    memory_step();
    network_poll();
    gpu_client_poll();
    process_turnaround();
    audio_poll();
    service_step();
    process_turnaround();
    if (random_ready != entropy_available()) {
        random_ready = entropy_available();
        page_host_entropy_status(random_ready, entropy_error());
    }
    smp_stop_on_failure();
    schedule();
    if (smp_online() != 1) return;
    /* Alone, CPU 0 runs the threads too, a slice a turn. */
    cpu_run_local();
    process_turnaround();
}
