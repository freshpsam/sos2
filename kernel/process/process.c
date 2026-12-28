#include "thread.h"
#include "boot/arguments.h"
#include "gpu/client.h"
#include "elf_load.h"
#include "platform.h"
#include "desktop/page_host.h"
#include "boot/runtime_files.h"
#include "desktop/apps.h"
#include "system/clock.h"
#include "desktop/battery.h"
#include "storage/fs.h"
#include "system/entropy.h"
#include "net/network.h"
#include "remote/telnet.h"
#include "audio/audio.h"
#include "machine.h"
#include "smp.h"
#include "kernel_io.h"
#include "board.h"
#include "system/update.h"
#include "spinlock.h"
#include <stddef.h>

/* A thread's time on a CPU before another ready thread may have it. */
#define SLICE_US 5000

static struct process *processes;
static struct process *next_process, *next_io;

static struct process *process_for(unsigned slot) {
    for (struct process *p = processes; p; p = p->next)
        if (p->pid == slot + 1) return p;
    return 0;
}

/* The scheduler's lock (kernel/spinlock.h) holds the list of processes and
 * their states, every thread's state, deadline, suspension and CPU,
 * running_mask, quiescing, the calls that wait for CPU 0, the idle CPUs and
 * the times. A thread is its CPU's from the moment that CPU takes it
 * (running_cpu) until it parks it again, both under the lock, the second
 * with the registers saved; CPU 0's while it is in T_CALL, T_SERVICE,
 * T_MEMORY, T_QUIESCE, T_GPU or T_EVENT; otherwise the lock's holder's. Only CPU 0
 * adds, removes and restarts processes, so it walks the list without the
 * lock, and it alone makes a thread unused or used. */
static struct spinlock sched CPU_PRIVATE;
static unsigned idle_cpus; /* CPUs that found no thread and wait for a nudge */
static struct process *current;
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
static bool frozen;
static struct thread *io_thread;
static bool background_turn;

/* The pool's free pages and those that outlive every process. */
static unsigned system_pages(void) {
    return pages_available() + gpu_client_kept_pages() + network_held_pages() +
           apps_held_pages() + page_host_held_pages();
}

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
    vm_cpu_free(p, PAGES(sizeof(*p)));
}

void set_ended(struct process *p) {
    spin_lock(&sched);
    p->ended = true;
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

/* sos2.jsc=OPTIONS: engine options for every web page process,
 * comma-separated (programs/browser/settings.h): JavaScriptCore's, to
 * compare the engine's tiers without rebuilding it, and the browser's own
 * testRunner=true for tests/wpt/run.py. */
static char engine_options[USER_START_OPTIONS_MAX];
static const char browser_program[] = "/bin/browser";
/* The GL library (sdk/gles), which pages and apps map; those that link
 * libgles use it. */
static const char gl_library[] = "/lib/gles";

/* The CPUs that run threads: CPU 0 keeps to the kernel's services when
 * others run. */
unsigned process_cpu_count(void) {
    /* Not __builtin_popcount: libgcc's uses AArch64's vector registers, which
     * are the programs'. */
    unsigned count = 0;
    for (unsigned others = smp_online() >> 1; others; others &= others - 1) ++count;
    return count ? count : 1;
}

/* A new surface's block, mapped read-only at USER_SURFACE_BASE; 0 if not. */
static unsigned map_surface(struct vm_space *space, uint32_t width, uint32_t height) {
    size_t bytes = (size_t)width * height * 4;
    if (bytes > USER_SURFACE_END - USER_SURFACE_BASE) return 0;
    unsigned pages = PAGES(bytes);
    unsigned block = vm_surface_create(pages);
    if (block && !vm_map_shared(space, block, USER_SURFACE_BASE, 0, pages, VM_READ)) return 0;
    return block;
}

/* Copies size bytes below *top, which they then start at, aligned as the stack. */
static bool push(struct vm_space *space, user_ptr *top, const void *data, size_t size) {
    *top = (*top - size) & ~(user_ptr)(USER_STACK_ALIGN - 1);
    return vm_copy_to_user(space, *top, data, size);
}

static bool spawn(struct process *p, uint32_t pid, const struct app *app) {
    spin_lock(&sched);
    *p = (struct process){
        .next = p->next, .pid = pid, .app = app, .terminal = p->terminal, .test = p->test};
    p->caps = role_caps(p);
    spin_unlock(&sched);
    const struct runtime_file *program = app ? app->program : runtime_file_find(browser_program);
    if (!program && (!app || app->system)) return false;
    /* A failed start is removed without another reap: release the per-process
     * file tables here, or the pool baseline check would report a leak. */
    const char *name = app ? app->id : "browser";
    if (!fs_space_init(&p->files, name, app && !app->system, p->test != 0) ||
        !vm_create(&p->space))
        goto failed;
    /* Built apps are verified and loaded directly from the data volume. */
    user_ptr entry;
    if (program ? !elf_load(&p->space, runtime_file_data(program), elf_memory, program->size,
                            app ? ELF_APP : ELF_ENGINE, &entry)
                : !app_launch(app, p->test ? &p->test->request : 0, &p->space, &entry))
        goto failed;
    user_ptr header = 0;
    const struct runtime_file *library =
        p->caps & CAP_THREADS ? runtime_file_find(gl_library) : 0;
    if (library &&
        !elf_load(&p->space, runtime_file_data(library), elf_memory, library->size, ELF_LIBRARY,
                  &header))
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
                               .cpus = process_cpu_count(),
                               .flags = (p->test ? USER_START_TESTING : 0u) |
                                        (p->terminal ? USER_START_TERMINAL : 0u),
                               .layout_width = page_host_surface_width(),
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
        if (!push(&p->space, &top, engine_options, strlen(engine_options) + 1)) goto failed;
        start.options = top;
    }
    const char *url = !app ? page_host_initial_url(pid - 1) : 0;
    if (url) {
        if (!push(&p->space, &top, url, strlen(url) + 1)) goto failed;
        start.url = top;
    }
    /* The start block (sdk/include/user_abi.h) tops the first thread's stack. */
    if (!push(&p->space, &top, &start, sizeof(start))) goto failed;
    /* A desktop Close/Open can arrive while the worker yields. Keep the
     * partial image owned until reaping, and never run a cancelled load. */
    if (p->ended) return true;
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

bool process_init(struct platform_devices *devices) {
    if (!runtime_files_init(devices) && (devices->initrd.start || devices->initrd.size))
        return false;
    (void)boot_argument_copy(devices->bootargs, "sos2.jsc=", engine_options,
                             sizeof(engine_options));
    system_update_init(devices);
    apps_init();
    page_host_redraw();
    boot_progress_report(BOOT_MEMORY, 0, 0);
    if (!machine_init(devices) || !vm_init(devices)) return false;
    const char *failure = timer_init(&machine_get()->timer);
    if (failure) panic(failure);
    user_runtime_init();
    smp_init(devices);
    boot_progress_report(BOOT_STORAGE, 0, 0);
    fs_init(devices);
    apps_load();
    page_host_redraw();
    boot_progress_report(BOOT_SECURITY, 0, 0);
    entropy_init(devices);
    boot_progress_report(BOOT_NETWORK, 0, 0);
    network_init(devices);
    audio_init(devices);
    boot_progress_report(BOOT_CLOCK, 0, 0);
    system_clock_init();
    battery_service(); /* First bus setup/sample belongs to the loading screen. */
    desktop_bar_device_error(BAR_DEVICE_STORAGE,
                             fs_persistent_ready() || fs_session_only() ? 0 : "");
    desktop_bar_device_error(BAR_DEVICE_RANDOM, entropy_error());
    return true;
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

int32_t create_thread(struct process *p, user_ptr address) {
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
void exit_thread(struct process *p, struct thread *t) {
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
    if (last) p->ended = true;
    spin_unlock(&sched);
    nudge(mask);
}

/* One suspension less: without any the thread may run. */
void resume_thread(struct thread *t) {
    spin_lock(&sched);
    unsigned mask = --t->suspended ? 0 : claim_for(t);
    spin_unlock(&sched);
    nudge(mask);
}

/* Runs a thread's call on CPU 0. current tells the desktop's calls that a
 * process's own asks. */
static void run_syscall(struct process *p, struct thread *t) {
    current = p;
    t->context.r[0] = (user_reg)syscall(p, t);
    current = 0;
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
    if (p->ended || p->quiescing) return 0;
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
    if (!p->quiescing || p->ended) return;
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
        run_syscall(p, t);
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
        if (!p->memory_jobs || p->ended) continue;
        for (unsigned i = 0; i < p->thread_end; ++i)
            if (p->threads[i].state == T_MEMORY && !p->threads[i].suspended)
                memory_slice(p, &p->threads[i]);
    }
}

static void reap(struct process *p) {
    /* Close may yield on a durable flush. Keep the address space and handles
     * alive until the outstanding operation and cleanup have both finished. */
    if (p->owned) {
        struct app_run *run = p->owned;
        p->owned = 0;
        app_discard(&p->files, &run->request);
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
             * error then. spawn starts with restart clear; a resume during
             * the load sets it again, and the page starts afresh on the next
             * turn. */
            if (p->ended && p->restart) {
                p->reap_pending = true;
                return;
            }
            bool closed = p->ended;
            set_ended(p);
            p->restart = false;
            if (p->test) {
                if (!closed) p->test->result.reason = USER_RUN_LOAD_FAILED;
            } else if (p->terminal) telnet_closed(p->pid);
            else if (!closed) p->parked = page_host_start_failed(p->pid - 1);
        } else if (!p->ended) {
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
    if (app && app->changed) app_closed(app);
    if (!processes && system_pages() != baseline_pages) panic("process page leak");
}

static bool background_pending(void) {
    return system_update_pending() || battery_pending() || audio_service_pending() ||
           system_clock_pending() || entropy_pending() || network_service_pending();
}

static void background_work(void) {
    static bool clock_turn;
    if (system_update_pending()) system_update_service();
    else if (battery_pending()) battery_service();
    else if (audio_service_pending()) audio_service();
    else if (entropy_pending()) entropy_service();
    else if (system_clock_pending() && (clock_turn || !network_service_pending())) {
        clock_turn = false;
        system_clock_service();
    } else {
        clock_turn = true;
        network_service_work();
    }
}

/* The service worker's turn: a thread's call (io_thread), a process's
 * teardown or, without a process, the kernel's own work. */
static void service_work(void *argument) {
    struct process *p = argument;
    if (!p) background_work();
    else if (io_thread) {
        io_thread->context.r[0] = (user_reg)service_call(p, io_thread->context.r);
        make_ready(io_thread);
    } else reap(p);
}

/* The next process with work for the service worker: its teardown, or a
 * thread's call (io_thread). */
static struct process *next_service(void) {
    unsigned count = 0;
    for (struct process *p = processes; p; p = p->next) ++count;
    while (count--) {
        struct process *p = next_io ? next_io : processes;
        next_io = p->next ? p->next : processes;
        /* A request runs beside the process's other threads, which never
         * wait for it (finish_quiescent). Teardown waits for every thread to
         * leave its CPU. */
        if (p->reap_pending) {
            spin_lock(&sched);
            unsigned busy = p->running_mask;
            spin_unlock(&sched);
            if (busy) continue;
            return p;
        }
        if (p->ended) continue;
        /* thread_end only grows, so the cursor stays below it. */
        unsigned end = p->thread_end;
        for (unsigned i = 0; i < end; ++i) {
            unsigned index = (p->next_service_thread + i) % end;
            if (p->threads[index].state != T_SERVICE || p->threads[index].suspended) continue;
            io_thread = &p->threads[index];
            p->next_service_thread = (index + 1) % end;
            return p;
        }
    }
    return 0;
}

static void service_step(void) {
    if (!kernel_io_busy()) {
        io_thread = 0;
        bool background = background_pending();
        /* Choose the background turn before advancing either process cursor.
         * Selecting then discarding a process skips the same busy page forever
         * when both page queues and the background queue stay ready. */
        struct process *p = background && background_turn ? 0 : next_service();
        if (p || background) {
            background_turn = p != 0;
            kernel_io_start(service_work, p);
        }
    }
    kernel_io_step();
}

int32_t open_slot(const struct app *app, bool terminal, struct app_run *test) {
    /* Only SYS_BROWSER(USER_BROWSER_OPEN) and Shell's test run can open a slot in a syscall. */
    if (current && !test && (app || terminal)) return USER_EBUSY;
    unsigned pid = 1;
    struct process **link = &processes;
    while (*link && (*link)->pid == pid) {
        ++pid;
        link = &(*link)->next;
    }
    if (pid > INT32_MAX - 1000) return USER_ENOMEM;
    /* By the first start, the buffers that drivers keep for good are taken. */
    if (!baseline_pages) baseline_pages = system_pages();
    /* CPU-only: dispatch scans these records on every pass, so keep them cached. */
    struct process *p = vm_cpu_alloc(PAGES(sizeof(*p)));
    if (!p) return USER_ENOMEM;
    if (!terminal && !test && !page_host_opened(pid - 1, app)) {
        vm_cpu_free(p, PAGES(sizeof(*p)));
        return USER_ENOMEM;
    }
    *p = (struct process){.next = *link,
                          .pid = pid,
                          .ended = true,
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

static bool browser_ready(void) {
    return entropy_available() && runtime_file_find(browser_program);
}

int32_t process_web_open(void) { return browser_ready() ? open_slot(0, false, 0) : USER_ENODEV; }

int32_t process_app_open(const struct app *app) {
    return app ? open_slot(app, false, 0) : USER_ENODEV;
}

int32_t process_terminal_open(void) {
    const struct app *shell = apps_shell();
    return shell ? open_slot(shell, true, 0) : USER_ENODEV;
}

bool process_app_running(const struct app *app) {
    for (struct process *p = processes; p; p = p->next)
        if (p->app == app) return true;
    return false;
}

void process_close(unsigned slot) {
    struct process *p = process_for(slot);
    if (!p || p->test) return;
    stop(p);
    set_ended(p);
    p->parked = p->restart = false;
}

int32_t process_web_park(unsigned slot) {
    struct process *p = process_for(slot);
    if (!p || p->app || p->parked || p->ended) return USER_ENODEV;
    network_close_process(p->pid);
    audio_close_process(p->pid);
    set_ended(p);
    p->restart = false;
    p->parked = p->reap_pending = true;
    return 0;
}

int32_t process_web_resume(unsigned slot) {
    struct process *p = process_for(slot);
    if (!p || !p->parked || !browser_ready()) return USER_ENODEV;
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
        if (p->ended || p->quiescing) continue;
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

/* A call that is done: its thread goes on with the result. */
static enum outcome answer(user_reg *r, user_result result) {
    r[0] = (user_reg)result;
    return GO_ON;
}

/* The calls a thread's own CPU handles: those about the thread, its
 * process's memory and its threads' waits, which touch no device and no
 * other process. The registers are the slice's trap. */
static enum outcome local_call(unsigned cpu, struct process *p, struct thread *t,
                               struct cpu_slice *slice) {
    user_reg *r = slice->trap.context.r;
    if (!fits_u32(r[SYSCALL_NUMBER])) return KERNEL;
    uint32_t number = (uint32_t)r[SYSCALL_NUMBER];
    switch (number) {
        case SYS_THREAD_TLS:
            /* r[1], if set, is the thread's completion word, as a created
             * thread's: the first thread's comes this way. */
            if ((r[0] && !vm_accessible(&p->space, r[0], 4, VM_READ)) ||
                (r[1] && ((r[1] & 3) || !vm_accessible(&p->space, r[1], 4, VM_WRITE))))
                return answer(r, USER_EFAULT);
            /* The CPU holds the thread's runtime: out, changed, in. */
            user_runtime_save(&slice->runtime);
            slice->runtime.thread_pointer = t->runtime.thread_pointer = r[0];
            user_runtime_restore(&slice->runtime);
            if (r[1]) t->completion = r[1];
            return answer(r, 0);
        case SYS_THREAD_WAIT:
        case SYS_THREAD_WAKE: {
            if (!fits_u32(r[1]) || (number == SYS_THREAD_WAIT && !fits_u32(r[2])))
                return answer(r, USER_EINVAL);
            user_ptr address = r[0];
            uint32_t expected = (uint32_t)r[1], timeout = (uint32_t)r[2];
            /* word == 0 on WAIT sleeps unconditionally (0 yields). */
            if (number == SYS_THREAD_WAIT && !address) {
                if (expected || timeout > 1000000) return answer(r, USER_EINVAL);
                r[0] = 0;
                if (!timeout) return PARK; /* a yield: ready, behind the others */
                save(t, slice);
                spin_lock(&sched);
                t->deadline = time_us() + timeout;
                block(cpu, p, t, T_SLEEP);
                return BLOCKED;
            }
            const uint32_t *word = (const uint32_t *)vm_resolve(&p->space, address, VM_READ);
            if ((address & 3) || !word) return answer(r, USER_EFAULT);
            if (number == SYS_THREAD_WAKE) {
                unsigned mask;
                spin_lock(&sched);
                unsigned woken = wake_word(p, address, expected, &mask);
                spin_unlock(&sched);
                nudge(mask);
                return answer(r, (user_result)woken);
            }
            /* A wait that would not block needs neither the lock nor the
             * registers saved: any value the word has during the call is an
             * answer. */
            uint32_t value = __atomic_load_n(word, __ATOMIC_RELAXED);
            if (value != expected) return answer(r, USER_EAGAIN);
            if (!timeout) return answer(r, USER_ETIMEDOUT);
            /* The word is read under the lock that a waker, having changed
             * it, takes to look for waiting threads: either this sees the
             * change, or the waker sees the thread. The page stays while
             * the thread is on its CPU (needs_quiescence). */
            save(t, slice);
            spin_lock(&sched);
            if (__atomic_load_n(word, __ATOMIC_RELAXED) != expected) {
                spin_unlock(&sched);
                return answer(r, USER_EAGAIN);
            }
            t->context.r[0] = 0;
            t->wait_address = address;
            t->wait_epoch = vm_epoch();
            t->deadline = deadline_after(timeout);
            block(cpu, p, t, T_WAIT);
            return BLOCKED;
        }
        case SYS_CLOCK_READ: {
            if (r[0] > USER_CLOCK_THREAD) return answer(r, USER_EINVAL);
            uint64_t value = time_us();
            if (r[0] == USER_CLOCK_REALTIME) {
                if (!system_clock_read(&value)) return answer(r, USER_ENODEV);
            } else if (r[0] == USER_CLOCK_PROCESS) {
                /* With this thread's time so far; its siblings' on other
                 * CPUs since they last parked comes when they do. */
                spin_lock(&sched);
                settle_time(cpu, p);
                value = p->cpu_us;
                spin_unlock(&sched);
            } else if (r[0] == USER_CLOCK_THREAD) value = t->cpu_us;
            return answer(r, vm_copy_to_user(&p->space, r[1], &value, 8) ? 0 : USER_EFAULT);
        }
        case SYS_MEMORY_MAP:
            if (!fits_u32(r[2]) || !fits_u32(r[3])) return answer(r, USER_EINVAL);
            return answer(r, memory_map(p, r[0], r[1], (uint32_t)r[2], (uint32_t)r[3]));
        case SYS_MEMORY_SYNC: return answer(r, memory_sync(p, r[0], r[1]));
        case SYS_MEMORY_INFO: {
            unsigned mapped = p->space.mapped_pages;
            unsigned available = mapped < USER_MEMORY_QUOTA ? USER_MEMORY_QUOTA - mapped : 0;
            if (available > pages_available()) available = pages_available();
            struct user_memory_info info = {PAGE_SIZE, mapped, p->peak_pages, USER_MEMORY_QUOTA,
                                            available};
            return answer(
                r, vm_copy_to_user(&p->space, r[0], &info, sizeof(info)) ? 0 : USER_EFAULT);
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
    if (!p->ended) {
        if (trap->vector == 2) outcome = local_call(cpu, p, t, slice);
        else if (arch_trap_unmapped(trap) && vm_fault(&p->space, trap->address)) outcome = GO_ON;
        else if (trap->vector == 3 && vm_code_fault(&p->space)) outcome = GO_ON;
        else if (trap->vector != 6) outcome = FATAL;
    }
    if (outcome == GO_ON) {
        if (p->space.mapped_pages > p->peak_pages) p->peak_pages = p->space.mapped_pages;
        /* On within its slice, unless CPU 0 waits for the process's threads
         * to stop (finish_quiescent) or has stopped it. The slice's timer
         * runs on meanwhile: a slice that ended during the call ends at the
         * thread's next instruction. */
        if (slice->now < t->slice_deadline && !p->quiescing && !p->ended && !frozen)
            return CPU_NEXT_SAME;
    }
    if (outcome != BLOCKED) {
        save(t, slice);
        vm_leave();
        spin_lock(&sched);
        if ((outcome == KERNEL || outcome == FATAL) && !p->ended) {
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
        set_ended(p);
        stop(p);
        return;
    }
    if (needs_quiescence(p, t->context.r)) {
        spin_lock(&sched);
        t->state = T_QUIESCE;
        ++p->quiescing;
        spin_unlock(&sched);
        finish_quiescent(p);
        return;
    }
    run_syscall(p, t);
    if (p->ended) {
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
                if (p->ended) {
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
        if (run && !p->ended && run->deadline && loop_time_us() >= run->deadline) {
            bool active = run->result.frames && (p->event_waits ||
                          (run->result.frames > 1 && run->last_frame + 500000 >= run->deadline));
            end_run(run, active ? USER_RUN_GRAPHICS : USER_RUN_TIMEOUT);
            continue;
        }
        if (!p->event_waits || p->ended) continue;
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
        if (p->ended) continue;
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
        bool runnable = !p->ended;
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
    desktop_bar_device_error(BAR_DEVICE_RANDOM, entropy_error());
    smp_stop_on_failure();
    schedule();
    if (smp_online() != 1) return;
    /* Alone, CPU 0 runs the threads too, a slice a turn. */
    cpu_run_local();
    process_turnaround();
}
