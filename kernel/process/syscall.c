#include "thread.h"
#include "audio/audio.h"
#include "desktop/apps.h"
#include "desktop/page_host.h"
#include "gpu/client.h"
#include "net/network.h"
#include "remote/telnet.h"
#include "system/entropy.h"
#include "system/update.h"

/* The capability (thread.h) that a process needs for each call. */
static const uint16_t syscall_cap[SYS_COUNT] = {
    [SYS_PROCESS_EXIT ... SYS_RANDOM_READ] = CAP_CORE,
    [SYS_THREAD_CREATE] = CAP_THREADS,
    [SYS_THREAD_EXIT ... SYS_THREAD_WAKE] = CAP_CORE,
    [SYS_THREAD_CONTROL] = CAP_ENGINE,
    [SYS_MEMORY_MAP ... SYS_PATH_RENAME] = CAP_CORE,
    [SYS_PATH_LOCK] = CAP_ENGINE,
    [SYS_VOLUME_INFO] = CAP_CORE,
    [SYS_NET_OPEN ... SYS_NET_STATUS] = CAP_NET,
    [SYS_SURFACE_PRESENT ... SYS_EVENT_READ] = CAP_SURFACE,
    [SYS_CLIPBOARD] = CAP_TEXT,
    [SYS_AUDIO_OPEN ... SYS_AUDIO_STATUS] = CAP_MEDIA,
    [SYS_TERMINAL_READ ... SYS_TERMINAL_WRITE] = CAP_TERMINAL,
    [SYS_GPU] = CAP_MEDIA,
    [SYS_BROWSER] = CAP_ENGINE,
    [SYS_APP_RUN] = CAP_SHELL,
    [SYS_UPDATE] = CAP_UPDATE,
    [SYS_MEMORY_SYNC] = CAP_ENGINE,
};

uint32_t role_caps(const struct process *p) {
    if (p->test) return CAP_CORE | CAP_THREADS | CAP_SURFACE | CAP_TERMINAL;
    if (!p->app)
        return CAP_CORE | CAP_THREADS | CAP_ENGINE | CAP_NET | CAP_SURFACE | CAP_TEXT | CAP_MEDIA;
    if (p->app == apps_shell())
        return CAP_CORE | CAP_NET | CAP_SHELL | CAP_UPDATE |
               (p->terminal ? CAP_TERMINAL : CAP_SURFACE | CAP_TEXT);
    if (p->app == apps_update())
        return CAP_CORE | CAP_NET | CAP_SURFACE | CAP_UPDATE | CAP_DOWNLOAD;
    return CAP_CORE | CAP_THREADS | CAP_NET | CAP_SURFACE | CAP_TEXT | CAP_MULTITOUCH | CAP_MEDIA;
}

static bool syscall_allowed(const struct process *p, user_reg number) {
    return number < SYS_COUNT && (p->caps & syscall_cap[(uint32_t)number]) != 0;
}

static uint32_t update_cap(uint32_t op, uint32_t size) {
    switch (op) {
        case USER_UPDATE_INFO ... USER_UPDATE_CANCEL: return CAP_UPDATE;
        case USER_UPDATE_RESTART: return size == 1 ? CAP_DOWNLOAD : CAP_UPDATE;
        case USER_UPDATE_TRY ... USER_UPDATE_LOG_PREVIOUS: return CAP_SHELL;
        default: return 0;
    }
}

static struct thread *thread_by_id(struct process *p, uint32_t id) {
    for (unsigned i = 0; i < p->thread_end; ++i)
        if (p->threads[i].state != T_UNUSED && p->threads[i].id == id) return &p->threads[i];
    return 0;
}

/* SYS_THREAD_CONTROL(USER_THREAD_SUSPEND)'s struct user_thread_context: the saved registers and,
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

/* SYS_RANDOM_READ's bytes from entropy_read_now or, on the service worker,
 * entropy_read: how many, or 0 for none. */
static user_result random_read(struct process *p, const user_reg *r,
                               size_t (*read)(void *, size_t)) {
    unsigned char bytes[256];
    size_t n = read(bytes, r[1]);
    bool copied = !n || vm_copy_to_user(&p->space, r[0], bytes, n);
    wipe(bytes, sizeof(bytes));
    return copied ? (user_result)n : USER_EFAULT;
}

/* [lower, upper) lies in the engine's JIT window (sdk/include/user_abi.h), which
 * only the browser's processes may use. */
static bool jit_window(const struct process *p, user_ptr lower, user_ptr upper) {
    return (p->caps & CAP_ENGINE) && lower >= USER_JIT_BASE && lower < upper &&
           upper <= USER_JIT_END;
}

/* Permissions a mapping may not have: writable code outside the JIT's
 * window, or anything without read. */
static bool permissions_refused(unsigned permissions, bool jit) {
    return ((permissions & 6) == 6 && !jit) || (permissions && !(permissions & VM_READ));
}

/* SYS_MEMORY_MAP, on the calling thread's CPU: count pages in [lower, upper),
 * at a multiple of the alignment its flags name. */
user_result memory_map(struct process *p, user_ptr lower, user_ptr upper, unsigned count,
                       uint32_t flags) {
    unsigned permissions = flags & 7u, shift = flags >> USER_MEMORY_ALIGN_SHIFT;
    bool jit = jit_window(p, lower, upper);
    if (((lower < USER_HEAP_BASE || upper > USER_HEAP_END) && !jit) || lower >= upper ||
        ((lower | upper) & (PAGE_SIZE - 1)) || !count || count > (upper - lower) / PAGE_SIZE ||
        shift > USER_MEMORY_ALIGN_MAX ||
        ((flags >> 3) & ((1u << (USER_MEMORY_ALIGN_SHIFT - 3)) - 1)) ||
        permissions_refused(permissions, jit))
        return USER_EINVAL;
    user_ptr address = vm_place(&p->space, count, 1u << shift, lower, upper, permissions);
    return address ? (user_result)address : USER_ENOMEM;
}

/* SYS_MEMORY_SYNC, on the calling thread's CPU: code the engine wrote in its
 * JIT window becomes what every CPU fetches. ARM32's programs cannot do that
 * themselves; the 64-bit ones do (sdk/runtime/system.c). */
user_result memory_sync(const struct process *p, user_ptr address, user_reg size) {
    if (!syscall_allowed(p, SYS_MEMORY_SYNC)) return USER_ENOSYS; /* local_call asks nothing */
    if (address < USER_JIT_BASE || address > USER_JIT_END || size > USER_JIT_END - address)
        return USER_EINVAL;
    if (size) vm_code_sync(&p->space, address, (size_t)size);
    return 0;
}

/* Memory mutations on CPU 0, the process quiescent (needs_quiescence). */
static user_result memory_call(struct process *p, struct thread *t, uint32_t number,
                               user_ptr address, unsigned count, unsigned flags) {
    bool jit = jit_window(p, address, address + (user_ptr)count * PAGE_SIZE);
    if (!count || count > (USER_HEAP_END - USER_HEAP_BASE) / PAGE_SIZE || (flags & ~7u) ||
        permissions_refused(flags, jit))
        return USER_EINVAL;
    if ((address & (PAGE_SIZE - 1)) ||
        (!jit && (address < USER_HEAP_BASE || address >= USER_HEAP_END ||
                  count > (USER_HEAP_END - address) / PAGE_SIZE)))
        return USER_EINVAL;
    for (unsigned i = 0; i < count; ++i)
        if (!vm_mapped(&p->space, address + i * PAGE_SIZE)) return USER_EINVAL;
    if (number == SYS_MEMORY_UNMAP && count >= MEMORY_JOB_PAGES) {
        if (!vm_unmap_begin(&p->space, address, count)) return USER_EINVAL;
        /* The thread waits while memory_step runs its unmapping. */
        t->memory = (struct memory_job){.address = address, .count = count};
        t->state = T_MEMORY;
        ++p->memory_jobs;
        return 0;
    }
    if (number == SYS_MEMORY_UNMAP) {
        /* One release, not a page at a time: it frees emptied tables once. */
        return vm_release(&p->space, address, count) ? 0 : USER_EINVAL;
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
int32_t input_read(struct process *p, const user_reg *r) {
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
        if (run->surface_told) return 0;
        struct user_event event = {.type = USER_EVENT_SURFACE,
                                   .x = (int32_t)page_host_surface_width(),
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
 * in a quiescent process, and keeps its state unless the call says other:
 * whoever has it then still finds its arguments, the first in place of a
 * result. */
user_result syscall(struct process *p, struct thread *t) {
    const user_reg *r = t->context.r;
    if (!syscall_allowed(p, r[SYSCALL_NUMBER])) return USER_ENOSYS;
    uint32_t number = (uint32_t)r[SYSCALL_NUMBER];
    switch (number) {
        case SYS_APP_RUN: return run_call(p, r[0], r[1], r[2], r[3]);
        case SYS_PROCESS_EXIT:
            if (p->test) p->test->result.status = (int32_t)r[0];
            set_ended(p);
            break;
        case SYS_THREAD_CREATE: return create_thread(p, r[0]);
        case SYS_THREAD_EXIT: exit_thread(p, t); break;
        case SYS_THREAD_CONTROL: {
            bool suspend = r[1] == USER_THREAD_SUSPEND;
            if (!suspend && (r[1] != USER_THREAD_RESUME || r[2])) return USER_EINVAL;
            struct thread *target = fits_u32(r[0]) ? thread_by_id(p, (uint32_t)r[0]) : 0;
            if (!target || target->state == T_DONE) return USER_ESRCH;
            if (target == t) return USER_EDEADLK;
            /* Suspending finds the process quiescent, the thread's registers
             * saved for the caller that asks for them; resuming need not. */
            if (suspend) {
                if (target->suspended == 16) return USER_EAGAIN;
                if (r[2] && !copy_thread_context(p, r[2], target)) return USER_EFAULT;
                ++target->suspended;
                return 0;
            }
            if (!target->suspended) return USER_EINVAL;
            resume_thread(target);
            return 0;
        }
        case SYS_RANDOM_READ: {
            if (r[1] > 256) return USER_EINVAL;
            if (!r[1]) return 0;
            if (!vm_accessible(&p->space, r[0], r[1], VM_WRITE)) return USER_EFAULT;
            if (!entropy_available()) return USER_ENODEV;
            /* A seeded generator answers at once; seeding waits in the
             * service worker. */
            user_result result = random_read(p, r, entropy_read_now);
            if (result) return result;
            t->state = T_SERVICE;
            break;
        }
        case SYS_MEMORY_PROTECT:
        case SYS_MEMORY_UNMAP:
        case SYS_MEMORY_DISCARD: {
            user_reg flags = number == SYS_MEMORY_PROTECT ? r[2] : 0;
            if (!fits_u32(r[1]) || !fits_u32(flags)) return USER_EINVAL;
            return memory_call(p, t, number, r[0], (uint32_t)r[1], (uint32_t)flags);
        }
        case SYS_AUDIO_OPEN:
        case SYS_AUDIO_CLOSE:
        case SYS_AUDIO_WRITE:
        case SYS_AUDIO_CONTROL:
        case SYS_AUDIO_STATUS: {
            user_reg count = (number == SYS_AUDIO_WRITE || number == SYS_AUDIO_CONTROL) ? r[2] : 0;
            if (!fits_u32(r[0])) return number == SYS_AUDIO_OPEN ? USER_EINVAL : USER_EBADF;
            if (!fits_u32(count) || (number == SYS_AUDIO_CONTROL && !fits_u32(r[1])))
                return USER_EINVAL;
            return audio_call(p->pid, &p->space, number, (uint32_t)r[0], r[1], (uint32_t)count);
        }
        case SYS_SURFACE_PRESENT: {
            struct user_surface_frame frame;
            if (!vm_copy_from_user(&p->space, &frame, r[0], sizeof(frame))) return USER_EFAULT;
            int32_t result = page_host_surface_present(p->pid - 1, &p->space, p->surface,
                                                       &frame, p->test ? &p->test->preview : 0);
            if (result >= 0 && p->test) {
                ++p->test->result.frames;
                p->test->last_frame = time_us();
            }
            return result;
        }
        case SYS_SURFACE_CONTROL: {
            if (!fits_u32(r[0]) || !fits_u32(r[1])) return USER_EINVAL;
            bool keyboard = r[0] == USER_SURFACE_KEYBOARD;
            if (keyboard || r[0] == USER_SURFACE_MULTITOUCH) {
                if (r[1] > 1) return USER_EINVAL;
                if (p->test) return 0;
                if (!(p->caps & (keyboard ? CAP_TEXT : CAP_MULTITOUCH))) return USER_ENOSYS;
                return keyboard ? page_host_surface_keyboard(p->pid - 1, (uint32_t)r[1])
                                : page_host_surface_multitouch(p->pid - 1, (uint32_t)r[1]);
            }
            if (r[0] != USER_SURFACE_HAPTIC || r[1]) return USER_EINVAL;
            return p->test ? USER_ENOSYS : page_host_haptic_tap(p->pid - 1);
        }
        case SYS_TERMINAL_WRITE:
            if (p->test) return capture(p, r[0], r[1]);
            if (!fits_u32(r[1])) return USER_EINVAL;
            return telnet_write(p->pid, &p->space, r[0], (uint32_t)r[1]);
        case SYS_TERMINAL_READ:
        case SYS_EVENT_READ: {
            if (!fits_u32(r[2])) return USER_EINVAL;
            int32_t count = input_read(p, r);
            uint32_t timeout = (uint32_t)r[2];
            if (count || !timeout || (p->test && number == SYS_TERMINAL_READ)) return count;
            /* event_step has the thread from here. */
            t->deadline = deadline_after(timeout);
            t->state = T_EVENT;
            ++p->event_waits;
            break;
        }
        case SYS_UPDATE: {
            if (!fits_u32(r[0]) || (r[0] != USER_UPDATE_INFO && !fits_u32(r[2])))
                return USER_EINVAL;
            uint32_t need = update_cap((uint32_t)r[0], (uint32_t)r[2]);
            if (!need) return USER_EINVAL;
            if (!(p->caps & need)) return USER_ENOSYS;
            if (r[0] == USER_UPDATE_INFO) return system_update_info(&p->space, r[1]);
            t->state = T_SERVICE;
            break;
        }
        case SYS_BROWSER: {
            /* A state, whose size is not told, or a text and its length. */
            union {
                struct user_browser_state state;
                char text[USER_BROWSER_URL_MAX];
            } in;
            bool state = r[0] == USER_BROWSER_STATE, open = r[0] == USER_BROWSER_OPEN;
            if (!state && !open && r[0] != USER_BROWSER_NOTICE) return USER_EINVAL;
            if (state ? r[2] != 0
                      : !r[2] || r[2] > (open ? USER_BROWSER_URL_MAX : USER_BROWSER_TITLE_MAX))
                return USER_EINVAL;
            if (!vm_copy_from_user(&p->space, &in, r[1], state ? sizeof(in.state) : r[2]))
                return USER_EFAULT;
            if (state) return page_host_browser_state(p->pid - 1, &in.state);
            return (open ? page_host_browser_open : desktop_bar_browser_notice)(p->pid - 1, in.text,
                                                                                r[2]);
        }
        case SYS_CLIPBOARD:
            if (r[0] == USER_CLIPBOARD_READ)
                return page_host_clipboard_read(p->pid - 1, &p->space, r[1], r[2]);
            if (r[0] == USER_CLIPBOARD_WRITE)
                return page_host_clipboard_write(p->pid - 1, &p->space, r[1], r[2]);
            return USER_EINVAL;
        case SYS_NET_OPEN:
        case SYS_NET_CLOSE:
        case SYS_NET_READ:
        case SYS_NET_WRITE:
        case SYS_NET_STATUS: return network_call(p->pid, &p->space, number, r[0], r[1], r[2]);
        case SYS_GPU:
            if (!fits_u32(r[0])) return USER_EINVAL;
            /* A wait for the GPU is a thread's own, not the service worker's,
             * which every process's file requests share. */
            if (r[0] == USER_GPU_WAIT) {
                int result = gpu_client_wait(p->gpu, &p->space, r[1], &t->gpu_fence, &t->deadline);
                if (result != 1) return result;
                t->state = T_GPU;
                return 0;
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
        default: return USER_ENOSYS;
    }
    return (user_result)r[0];
}

/* The calls that need the process's other threads out of user mode first:
 * they take mappings away or change what they allow, which CPUs cache, or
 * take a thread's registers. New mappings need not: their entries go from
 * invalid to lazy, which no CPU caches, and a first touch fills one under
 * the space's lock. */
bool needs_quiescence(const struct process *p, const user_reg *r) {
    if (!syscall_allowed(p, r[SYSCALL_NUMBER])) return false;
    switch ((uint32_t)r[SYSCALL_NUMBER]) {
        case SYS_MEMORY_PROTECT:
        case SYS_MEMORY_UNMAP:
        case SYS_MEMORY_DISCARD: return true;
        case SYS_THREAD_CONTROL: return r[1] == USER_THREAD_SUSPEND;
        default: return false;
    }
}

/* A thread's call that may wait. */
user_result service_call(struct process *p, const user_reg *r) {
    uint32_t number = (uint32_t)r[SYSCALL_NUMBER];
    if (number == SYS_GPU) return gpu_client_call(&p->gpu, &p->space, (uint32_t)r[0], r[1]);
    if (number == SYS_UPDATE)
        return system_update_call(p->pid, &p->space, (uint32_t)r[0], r[1], (uint32_t)r[2]);
    if (number != SYS_RANDOM_READ)
        return fs_call(&p->files, &p->space, number, r[0], r[1], r[2], r[3]);
    user_result size = random_read(p, r, entropy_read);
    return size ? size : entropy_available() ? USER_EAGAIN : USER_ENODEV;
}
