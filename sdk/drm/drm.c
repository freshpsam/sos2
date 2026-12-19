/* libdrm for SOS2: the libdrm functions Mesa uses, and a render node,
 * /dev/dri/renderD128, served in user space over SYS_GPU:
 * - an msm platform node for the phones' Adreno 3xx (Nexus 5 A330, Redmi 2
 *   A306), serving Mesa's freedreno;
 * - an i915 PCI node for x64 PCs' Intel Gen9 integrated GPUs (Skylake through
 *   Comet Lake), serving Mesa's iris.
 *
 * A description's buffer objects, contexts and syncobjs are released when it
 * closes. There are no buffer descriptors (PRIME). */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sos2/system.h>
#include <time.h>
#include <xf86drm.h>
#include <msm_drm.h>
#include <i915_drm.h>

#define RENDER_NODE "/dev/dri/renderD128"
/* Both Adreno and Intel support 4096 buffer handles per process. */
#define OBJECTS     USER_GPU_ADRENO_HANDLE_MAX
#define SYNCOBJS    512u
#define PAGE        4096u

_Static_assert(USER_GPU_INTEL_HANDLE_MAX == USER_GPU_ADRENO_HANDLE_MAX,
               "drm object table matches both GPU drivers");

/* queues: msm submit queues made; intel_ctxs: bitmap of live Intel contexts. */
struct file {
    uint32_t queues;
    uint32_t intel_ctxs;
};

static bool valid_queue(const struct file *file, uint32_t id) {
    return id <= __atomic_load_n(&file->queues, __ATOMIC_RELAXED);
}

/* A buffer object: its kernel handle, where the kernel mapped it, active mmap
 * references, and (for i915) tiling metadata. Closing while mapped defers the
 * kernel CLOSE until the last munmap drops maps to 0. */
struct object {
    struct file *owner;
    uint32_t kernel, size, maps;
    uint32_t tiling_mode, stride;
    bool closed;
    void *mapping;
};

/* Binary syncobj (used by Intel iris for batch/fence synchronization). */
struct syncobj {
    struct file *owner;
    bool signaled;
    uint32_t fence;
};

static struct object objects[OBJECTS + 1];
static unsigned hint = 1, high;
static struct syncobj syncobjs[SYNCOBJS + 1];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static bool slot_in_use(const struct object *o) { return o->owner || o->maps; }

static int fail(int error) {
    errno = error;
    return -1;
}

static int fail_sos2(int result) {
    errno = -result;
    return -1;
}

static uint32_t pages(uint32_t size) { return (size + PAGE - 1) & ~(PAGE - 1); }

static uintptr_t address(const void *p) { return (uintptr_t)p; }

static struct object *find(struct file *file, uint32_t handle) {
    return handle && handle <= OBJECTS && objects[handle].owner == file &&
                   !objects[handle].closed && objects[handle].mapping
               ? &objects[handle]
               : NULL;
}

static void release_handle(unsigned handle) {
    objects[handle] = (struct object){0};
    if (handle < hint) hint = handle;
    while (high && !slot_in_use(&objects[high])) --high;
}

/* Which GPU driver the kernel offered when first asked (0 = none). */
static int gpu_kind(void) {
    static int kind = INT32_MIN;
    int known = __atomic_load_n(&kind, __ATOMIC_RELAXED);
    if (known == INT32_MIN) {
        known = sos2_gpu(USER_GPU_INFO, 0);
        if (known < 0) known = 0;
        __atomic_store_n(&kind, known, __ATOMIC_RELAXED);
    }
    return known;
}

static bool is_adreno(void) { return gpu_kind() == USER_GPU_ADRENO; }

static bool is_intel(void) { return gpu_kind() == USER_GPU_INTEL; }

static uint32_t close_op(void) {
    return is_intel() ? USER_GPU_INTEL_CLOSE : USER_GPU_ADRENO_CLOSE;
}

static unsigned reserve(struct file *file) {
    pthread_mutex_lock(&lock);
    unsigned handle = hint;
    while (handle <= OBJECTS && slot_in_use(&objects[handle])) ++handle;
    if (handle <= OBJECTS) {
        objects[handle] = (struct object){.owner = file};
        hint = handle + 1;
        if (handle > high) high = handle;
    }
    pthread_mutex_unlock(&lock);
    if (handle <= OBJECTS) return handle;
    errno = ENOMEM;
    return 0;
}

static int object_call(struct file *file, uint32_t handle,
                       int (*call)(struct object *, uint32_t, void *), void *argument) {
    pthread_mutex_lock(&lock);
    struct object *o = find(file, handle);
    int result = o ? call(o, handle, argument) : fail(ENOENT);
    pthread_mutex_unlock(&lock);
    return result;
}

static int gem_close(struct file *file, struct drm_gem_close *c) {
    pthread_mutex_lock(&lock);
    struct object *o = find(file, c->handle);
    uint32_t kernel = o ? o->kernel : 0;
    bool close_now = false;
    if (o) {
        if (o->maps) {
            o->owner = NULL;
            o->closed = true;
        } else {
            release_handle(c->handle);
            close_now = true;
        }
    }
    pthread_mutex_unlock(&lock);
    if (!o) return fail(EINVAL);
    if (!close_now) return 0;
    int result = sos2_gpu(close_op(), kernel);
    return result < 0 ? fail_sos2(result) : 0;
}

static int version(struct drm_version *v) {
    const char *text[3];
    if (is_intel()) {
        v->version_major = 1;
        v->version_minor = 6;
        v->version_patchlevel = 0;
        text[0] = "i915";
        text[1] = "0";
        text[2] = "Intel Gen9 over SOS2 SYS_GPU";
    } else {
        v->version_major = 1;
        v->version_minor = 5;
        v->version_patchlevel = 0;
        text[0] = "msm";
        text[1] = "0";
        text[2] = "Adreno 3xx over SOS2 SYS_GPU";
    }
    char *out[3] = {v->name, v->date, v->desc};
    __kernel_size_t *length[3] = {&v->name_len, &v->date_len, &v->desc_len};
    for (unsigned i = 0; i < 3; ++i) {
        size_t n = strlen(text[i]);
        if (out[i] && *length[i]) memcpy(out[i], text[i], n < *length[i] ? n : *length[i]);
        *length[i] = n;
    }
    return 0;
}

static int get_cap(struct drm_get_cap *c) {
    switch (c->capability) {
        case DRM_CAP_PRIME: c->value = 0; return 0;
        case DRM_CAP_SYNCOBJ: c->value = is_intel() ? 1 : 0; return 0;
        case DRM_CAP_SYNCOBJ_TIMELINE: c->value = 0; return 0;
        case DRM_CAP_TIMESTAMP_MONOTONIC: c->value = 1; return 0;
        default: return fail(EINVAL);
    }
}

static void store_barrier(void) {
#if defined(__arm__) || defined(__aarch64__)
    __asm__ volatile("dsb sy" ::: "memory");
#else
    __sync_synchronize();
#endif
}

/* --- Adreno (msm) backend --- */

static int adreno_status(struct user_gpu_adreno_status *s) {
    int result = sos2_gpu(USER_GPU_ADRENO_STATUS, address(s));
    return result < 0 ? fail_sos2(result) : 0;
}

static uint64_t microseconds_left(const struct drm_msm_timespec *t) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (t->tv_sec < now.tv_sec) return 0;
    uint64_t sec = (uint64_t)t->tv_sec - (uint64_t)now.tv_sec;
    int64_t nsec = (int64_t)t->tv_nsec - (int64_t)now.tv_nsec;
    if (nsec < 0) {
        if (!sec) return 0;
        --sec;
        nsec += 1000000000LL;
    }
    if (sec >= UINT64_MAX / 1000000ULL - 1) return UINT64_MAX;
    return sec * 1000000ULL + (uint64_t)(nsec + 999) / 1000ULL;
}

static int adreno_wait(uint32_t fence, uint32_t handle, uint32_t us) {
    struct user_gpu_adreno_wait w = {fence, handle, us};
    int result = sos2_gpu(USER_GPU_ADRENO_WAIT, address(&w));
    return result < 0 ? fail_sos2(result) : 0;
}

static int adreno_wait_until(uint32_t fence, uint32_t handle, bool poll,
                             const struct drm_msm_timespec *timeout) {
    if (poll) return adreno_wait(fence, handle, 0);
    if (!timeout || timeout->tv_nsec < 0 || timeout->tv_nsec >= 1000000000LL) return fail(EINVAL);
    for (;;) {
        uint64_t left = microseconds_left(timeout);
        uint32_t step = left >= UINT32_MAX ? UINT32_MAX - 1 : (uint32_t)left;
        int result = adreno_wait(fence, handle, step);
        if (!result || errno != ETIMEDOUT || left <= step) return result;
    }
}

static int msm_get_param(struct drm_msm_param *p) {
    struct user_gpu_adreno_status s;
    if (p->pipe != MSM_PIPE_3D0) return fail(EINVAL);
    if (adreno_status(&s)) return -1;
    switch (p->param) {
        case MSM_PARAM_GPU_ID: p->value = s.gpu_id; return 0;
        case MSM_PARAM_CHIP_ID: p->value = s.chip_id; return 0;
        case MSM_PARAM_MAX_FREQ: p->value = s.max_frequency; return 0;
        case MSM_PARAM_GMEM_SIZE: p->value = s.gmem_size; return 0;
        case MSM_PARAM_GMEM_BASE: p->value = 0x100000; return 0;
        case MSM_PARAM_PRIORITIES: p->value = 1; return 0;
        case MSM_PARAM_FAULTS: p->value = s.page_faults; return 0;
        default: return fail(EINVAL);
    }
}

static int msm_gem_new(struct file *file, struct drm_msm_gem_new *n) {
    if (!n->size || n->size > USER_GPU_ADRENO_BUFFER_MAX || (n->flags & MSM_BO_CACHED_COHERENT) ||
        (n->flags & ~(MSM_BO_SCANOUT | MSM_BO_GPU_READONLY | MSM_BO_NO_SHARE | MSM_BO_CACHE_MASK)))
        return fail(EINVAL);
    unsigned handle = reserve(file);
    if (!handle) return -1;
    struct user_gpu_adreno_buffer k = {(uint32_t)n->size, 0, 0};
    int result = sos2_gpu(USER_GPU_ADRENO_NEW, address(&k));
    pthread_mutex_lock(&lock);
    if (result < 0) release_handle(handle);
    else {
        objects[handle].kernel = k.handle;
        objects[handle].size = (uint32_t)n->size;
        objects[handle].mapping = (void *)(uintptr_t)k.address;
    }
    pthread_mutex_unlock(&lock);
    if (result < 0) return fail_sos2(result);
    n->handle = handle;
    return 0;
}

static int msm_gem_info(struct object *o, uint32_t handle, void *argument) {
    struct drm_msm_gem_info *i = argument;
    switch (i->info) {
        case MSM_INFO_GET_OFFSET: i->value = (uint64_t)handle * PAGE; return 0;
        case MSM_INFO_GET_IOVA: i->value = (uintptr_t)o->mapping; return 0;
        case MSM_INFO_GET_FLAGS: i->value = 0; return 0;
        case MSM_INFO_SET_NAME: return 0;
        case MSM_INFO_GET_NAME: i->len = 0; return 0;
        default: return fail(EINVAL);
    }
}

static int msm_cpu_prep(struct object *o, uint32_t handle, void *argument) {
    (void)handle;
    const struct drm_msm_gem_cpu_prep *p = argument;
    if (p->op & ~(uint32_t)MSM_PREP_FLAGS) return fail(EINVAL);
    bool poll = (p->op & MSM_PREP_NOSYNC) != 0;
    uint32_t kernel = o->kernel;
    pthread_mutex_unlock(&lock);
    int result = adreno_wait_until(0, kernel, poll, &p->timeout);
    if (result && poll && errno == ETIMEDOUT) errno = EBUSY;
    pthread_mutex_lock(&lock);
    return result;
}

static int msm_madvise(struct object *o, uint32_t handle, void *argument) {
    (void)o;
    (void)handle;
    ((struct drm_msm_gem_madvise *)argument)->retained = 1;
    return 0;
}

static int msm_submit_job(const struct drm_msm_gem_submit_cmd *cmds, uint32_t count,
                          const uint32_t *handles, uint32_t buffers, uint32_t *fence) {
    struct user_gpu_adreno_command commands[USER_GPU_ADRENO_COMMAND_MAX];
    for (uint32_t i = 0; i < count; ++i)
        commands[i] = (struct user_gpu_adreno_command){handles[cmds[i].submit_idx],
                                                       cmds[i].submit_offset, cmds[i].size};
    struct user_gpu_adreno_submit k = {address(commands), address(handles), count, buffers, 0};
    store_barrier();
    int result;
    while ((result = sos2_gpu(USER_GPU_ADRENO_SUBMIT, address(&k))) == -EAGAIN) {
        struct user_gpu_adreno_status status;
        int asked = sos2_gpu(USER_GPU_ADRENO_STATUS, address(&status));
        if (asked < 0) return asked;
        uint32_t next = status.retired + 1;
        if (!next) next = 1;
        (void)adreno_wait(next, 0, 1000000);
    }
    *fence = k.fence;
    return result;
}

static int msm_gem_submit(struct file *file, struct drm_msm_gem_submit *s) {
    const uint32_t allowed = MSM_PIPE_ID_MASK | MSM_SUBMIT_NO_IMPLICIT | MSM_SUBMIT_FENCE_FD_IN;
    if ((s->flags & MSM_PIPE_ID_MASK) != MSM_PIPE_3D0 || (s->flags & ~allowed) ||
        s->nr_in_syncobjs || s->nr_out_syncobjs || !s->nr_cmds ||
        s->nr_bos > USER_GPU_ADRENO_HANDLE_MAX || !valid_queue(file, s->queueid))
        return fail(EINVAL);
    if (!s->cmds || (s->nr_bos && !s->bos)) return fail(EFAULT);
    const struct drm_msm_gem_submit_bo *bos = (const void *)(uintptr_t)s->bos;
    const struct drm_msm_gem_submit_cmd *cmds = (const void *)(uintptr_t)s->cmds;
    uint32_t *handles = s->nr_bos ? malloc((size_t)s->nr_bos * sizeof(*handles)) : NULL;
    if (s->nr_bos && !handles) return fail(ENOMEM);
    bool known = true;
    pthread_mutex_lock(&lock);
    for (uint32_t i = 0; i < s->nr_bos && known; ++i) {
        struct object *o = find(file, bos[i].handle);
        if (o) handles[i] = o->kernel;
        else known = false;
    }
    pthread_mutex_unlock(&lock);
    if (!known) {
        free(handles);
        return fail(EINVAL);
    }
    for (uint32_t i = 0; i < s->nr_cmds; ++i) {
        const struct drm_msm_gem_submit_cmd *c = &cmds[i];
        if (c->type != MSM_SUBMIT_CMD_BUF || c->nr_relocs || c->submit_idx >= s->nr_bos) {
            free(handles);
            return fail(EINVAL);
        }
    }
    uint32_t fence = 0, chunk = USER_GPU_ADRENO_COMMAND_MAX;
    for (uint32_t done = 0; done < s->nr_cmds;) {
        uint32_t count = s->nr_cmds - done < chunk ? s->nr_cmds - done : chunk;
        uint32_t job_fence = 0;
        int result = msm_submit_job(cmds + done, count, handles, s->nr_bos, &job_fence);
        if (result == -EFBIG && count > 1) {
            chunk = (count + 1) / 2;
            continue;
        }
        if (result < 0) {
            if (done) {
                s->fence = fence;
                s->fence_fd = -1;
            }
            free(handles);
            return fail_sos2(result);
        }
        fence = job_fence;
        done += count;
    }
    free(handles);
    s->fence = fence;
    s->fence_fd = -1;
    return 0;
}

static size_t msm_size(unsigned command) {
    switch (command) {
        case DRM_MSM_GET_PARAM:
        case DRM_MSM_SET_PARAM: return sizeof(struct drm_msm_param);
        case DRM_MSM_GEM_NEW: return sizeof(struct drm_msm_gem_new);
        case DRM_MSM_GEM_INFO: return sizeof(struct drm_msm_gem_info);
        case DRM_MSM_GEM_CPU_PREP: return sizeof(struct drm_msm_gem_cpu_prep);
        case DRM_MSM_GEM_CPU_FINI: return sizeof(struct drm_msm_gem_cpu_fini);
        case DRM_MSM_GEM_SUBMIT: return sizeof(struct drm_msm_gem_submit);
        case DRM_MSM_WAIT_FENCE: return sizeof(struct drm_msm_wait_fence);
        case DRM_MSM_GEM_MADVISE: return sizeof(struct drm_msm_gem_madvise);
        case DRM_MSM_SUBMITQUEUE_NEW: return sizeof(struct drm_msm_submitqueue);
        case DRM_MSM_SUBMITQUEUE_CLOSE: return sizeof(uint32_t);
        case DRM_MSM_SUBMITQUEUE_QUERY: return sizeof(struct drm_msm_submitqueue_query);
        default: return 0;
    }
}

static int msm_ioctl(struct file *file, unsigned long request, void *argument) {
    unsigned number = request & 0xffu;
    if (IOCGROUP(request) != DRM_IOCTL_BASE || number < DRM_COMMAND_BASE ||
        !msm_size(number - DRM_COMMAND_BASE) ||
        IOCPARM_LEN(request) != msm_size(number - DRM_COMMAND_BASE))
        return fail(EINVAL);
    switch (number) {
        case DRM_COMMAND_BASE + DRM_MSM_GET_PARAM: return msm_get_param(argument);
        case DRM_COMMAND_BASE + DRM_MSM_SET_PARAM: {
            const struct drm_msm_param *p = argument;
            return p->param == MSM_PARAM_COMM || p->param == MSM_PARAM_CMDLINE ? 0 : fail(EINVAL);
        }
        case DRM_COMMAND_BASE + DRM_MSM_GEM_NEW: return msm_gem_new(file, argument);
        case DRM_COMMAND_BASE + DRM_MSM_GEM_INFO:
            return object_call(file, ((struct drm_msm_gem_info *)argument)->handle, msm_gem_info,
                               argument);
        case DRM_COMMAND_BASE + DRM_MSM_GEM_CPU_PREP:
            return object_call(file, ((struct drm_msm_gem_cpu_prep *)argument)->handle, msm_cpu_prep,
                               argument);
        case DRM_COMMAND_BASE + DRM_MSM_GEM_CPU_FINI: return 0;
        case DRM_COMMAND_BASE + DRM_MSM_GEM_SUBMIT: return msm_gem_submit(file, argument);
        case DRM_COMMAND_BASE + DRM_MSM_WAIT_FENCE: {
            const struct drm_msm_wait_fence *w = argument;
            if (!valid_queue(file, w->queueid)) return fail(EINVAL);
            return w->fence ? adreno_wait_until(w->fence, 0, false, &w->timeout) : 0;
        }
        case DRM_COMMAND_BASE + DRM_MSM_GEM_MADVISE:
            return object_call(file, ((struct drm_msm_gem_madvise *)argument)->handle, msm_madvise,
                               argument);
        case DRM_COMMAND_BASE + DRM_MSM_SUBMITQUEUE_NEW: {
            struct drm_msm_submitqueue *q = argument;
            if (q->flags & ~(uint32_t)MSM_SUBMITQUEUE_ALLOW_PREEMPT || q->prio) return fail(EINVAL);
            q->id = __atomic_add_fetch(&file->queues, 1, __ATOMIC_RELAXED);
            return 0;
        }
        case DRM_COMMAND_BASE + DRM_MSM_SUBMITQUEUE_CLOSE: return 0;
        case DRM_COMMAND_BASE + DRM_MSM_SUBMITQUEUE_QUERY: {
            struct drm_msm_submitqueue_query *q = argument;
            struct user_gpu_adreno_status status;
            if (q->param != MSM_SUBMITQUEUE_PARAM_FAULTS || !valid_queue(file, q->id))
                return fail(EINVAL);
            if (!q->data) {
                q->len = sizeof(uint64_t);
                return 0;
            }
            if (q->len < sizeof(uint64_t)) return fail(EINVAL);
            if (adreno_status(&status)) return -1;
            uint64_t faults = status.page_faults;
            memcpy((void *)(uintptr_t)q->data, &faults, sizeof(faults));
            return 0;
        }
        default: return fail(EINVAL);
    }
}

/* --- Intel Gen9 (i915) backend & binary syncobjs --- */

static int intel_status(struct user_gpu_intel_status *s) {
    int result = sos2_gpu(USER_GPU_INTEL_STATUS, address(s));
    return result < 0 ? fail_sos2(result) : 0;
}

static int intel_wait_us(uint32_t fence, uint32_t handle, uint32_t us) {
    struct user_gpu_intel_wait w = {fence, handle, us};
    int result = sos2_gpu(USER_GPU_INTEL_WAIT, address(&w));
    return result < 0 ? fail_sos2(result) : 0;
}

static int64_t monotonic_ns(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000000000LL + (int64_t)now.tv_nsec;
}

static int intel_wait_abs_ns(uint32_t fence, uint32_t handle, int64_t abs_ns) {
    if (abs_ns <= 0) {
        int r = intel_wait_us(fence, handle, 0);
        if (r && errno == ETIMEDOUT) errno = ETIME;
        return r;
    }
    for (;;) {
        int64_t now = monotonic_ns();
        if (abs_ns <= now) {
            int r = intel_wait_us(fence, handle, 0);
            if (r && errno == ETIMEDOUT) errno = ETIME;
            return r;
        }
        uint64_t left_us = (uint64_t)(abs_ns - now + 999) / 1000ULL;
        uint32_t step = left_us >= UINT32_MAX ? UINT32_MAX - 1u : (uint32_t)left_us;
        int r = intel_wait_us(fence, handle, step);
        if (!r) return 0;
        if (errno != ETIMEDOUT) return -1;
        if (left_us <= step) {
            errno = ETIME;
            return -1;
        }
    }
}

static int syncobj_create(struct file *file, struct drm_syncobj_create *arg) {
    pthread_mutex_lock(&lock);
    uint32_t handle = 0;
    for (uint32_t i = 1; i <= SYNCOBJS; ++i)
        if (!syncobjs[i].owner) {
            syncobjs[i] = (struct syncobj){
                .owner = file,
                .signaled = (arg->flags & DRM_SYNCOBJ_CREATE_SIGNALED) != 0,
            };
            handle = i;
            break;
        }
    pthread_mutex_unlock(&lock);
    if (!handle) return fail(ENOMEM);
    arg->handle = handle;
    return 0;
}

static int syncobj_destroy(struct file *file, const struct drm_syncobj_destroy *arg) {
    pthread_mutex_lock(&lock);
    bool ok = arg->handle && arg->handle <= SYNCOBJS && syncobjs[arg->handle].owner == file;
    if (ok) syncobjs[arg->handle] = (struct syncobj){0};
    pthread_mutex_unlock(&lock);
    return ok ? 0 : fail(EINVAL);
}

static int syncobj_reset_or_signal(struct file *file, const struct drm_syncobj_array *arg,
                                   bool signal) {
    if (!arg->count_handles) return 0;
    if (!arg->handles) return fail(EFAULT);
    const uint32_t *handles = (const uint32_t *)(uintptr_t)arg->handles;
    pthread_mutex_lock(&lock);
    for (uint32_t i = 0; i < arg->count_handles; ++i) {
        uint32_t h = handles[i];
        if (!h || h > SYNCOBJS || syncobjs[h].owner != file) {
            pthread_mutex_unlock(&lock);
            return fail(EINVAL);
        }
    }
    for (uint32_t i = 0; i < arg->count_handles; ++i) {
        syncobjs[handles[i]].signaled = signal;
        syncobjs[handles[i]].fence = 0;
    }
    pthread_mutex_unlock(&lock);
    return 0;
}

static int syncobj_wait(struct file *file, struct drm_syncobj_wait *arg) {
    if (arg->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT) return fail(EINVAL);
    if (!arg->count_handles) return 0;
    if (!arg->handles) return fail(EFAULT);
    const uint32_t *handles = (const uint32_t *)(uintptr_t)arg->handles;
    bool wait_all = (arg->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) != 0;

    uint32_t stack_fences[64];
    bool stack_signaled[64];
    uint32_t *fences = stack_fences;
    bool *signaled = stack_signaled;
    if (arg->count_handles > 64) {
        if (arg->count_handles > SYNCOBJS) return fail(EINVAL);
        fences = malloc((size_t)arg->count_handles * sizeof(*fences));
        signaled = malloc((size_t)arg->count_handles * sizeof(*signaled));
        if (!fences || !signaled) {
            free(fences == stack_fences ? NULL : fences);
            free(signaled == stack_signaled ? NULL : signaled);
            return fail(ENOMEM);
        }
    }

    int err = 0;
    pthread_mutex_lock(&lock);
    for (uint32_t i = 0; i < arg->count_handles; ++i) {
        uint32_t h = handles[i];
        if (!h || h > SYNCOBJS || syncobjs[h].owner != file) {
            err = EINVAL;
            break;
        }
        signaled[i] = syncobjs[h].signaled;
        fences[i] = syncobjs[h].fence;
    }
    pthread_mutex_unlock(&lock);

    int ret = 0;
    if (err) {
        ret = fail(err);
    } else if (wait_all) {
        uint32_t max_fence = 0;
        for (uint32_t i = 0; i < arg->count_handles; ++i) {
            if (signaled[i]) continue;
            if (!fences[i]) {
                ret = fail(EINVAL);
                break;
            }
            if (!max_fence || (int32_t)(fences[i] - max_fence) > 0) max_fence = fences[i];
        }
        if (!ret && max_fence) ret = intel_wait_abs_ns(max_fence, 0, arg->timeout_nsec);
        if (!ret) arg->first_signaled = 0;
    } else {
        uint32_t min_fence = 0, min_idx = 0;
        bool found_signaled = false;
        for (uint32_t i = 0; i < arg->count_handles; ++i) {
            if (signaled[i]) {
                arg->first_signaled = i;
                found_signaled = true;
                break;
            }
            if (fences[i] && (!min_fence || (int32_t)(fences[i] - min_fence) < 0)) {
                min_fence = fences[i];
                min_idx = i;
            }
        }
        if (!found_signaled) {
            if (!min_fence) ret = fail(EINVAL);
            else {
                ret = intel_wait_abs_ns(min_fence, 0, arg->timeout_nsec);
                if (!ret) arg->first_signaled = min_idx;
            }
        }
    }

    if (fences != stack_fences) free(fences);
    if (signaled != stack_signaled) free(signaled);
    return ret;
}

static int i915_get_param(struct drm_i915_getparam *gp) {
    if (!gp->value) return fail(EFAULT);
    struct user_gpu_intel_status s;
    if (intel_status(&s)) return -1;
    switch (gp->param) {
        case I915_PARAM_CHIPSET_ID: *gp->value = (int)s.device_id; return 0;
        case I915_PARAM_REVISION: *gp->value = (int)s.revision; return 0;
        case I915_PARAM_CS_TIMESTAMP_FREQUENCY: *gp->value = (int)s.timestamp_frequency; return 0;
        case I915_PARAM_HAS_ALIASING_PPGTT: *gp->value = I915_GEM_PPGTT_FULL; return 0;
        case I915_PARAM_HAS_LLC:
        case I915_PARAM_HAS_GEM:
        case I915_PARAM_HAS_RELAXED_DELTA:
        case I915_PARAM_HAS_RELAXED_FENCING:
        case I915_PARAM_HAS_GEN7_SOL_RESET:
        case I915_PARAM_HAS_WAIT_TIMEOUT:
        case I915_PARAM_HAS_EXECBUF2:
        case I915_PARAM_HAS_EXEC_SOFTPIN:
        case I915_PARAM_HAS_EXEC_NO_RELOC:
        case I915_PARAM_HAS_EXEC_HANDLE_LUT:
        case I915_PARAM_HAS_EXEC_BATCH_FIRST:
        case I915_PARAM_HAS_EXEC_FENCE:
        case I915_PARAM_HAS_EXEC_FENCE_ARRAY:
        case I915_PARAM_HAS_EXEC_ASYNC:
        case I915_PARAM_HAS_CONTEXT_ISOLATION: *gp->value = 1; return 0;
        case I915_PARAM_MMAP_VERSION:
        case I915_PARAM_MMAP_GTT_VERSION: *gp->value = 4; return 0;
        case I915_PARAM_CMD_PARSER_VERSION: *gp->value = 10; return 0;
        case I915_PARAM_SLICE_MASK: *gp->value = (int)s.slice_mask; return 0;
        case I915_PARAM_SUBSLICE_MASK: *gp->value = (int)s.subslice_mask; return 0;
        case I915_PARAM_SUBSLICE_TOTAL: {
            int total = 0;
            for (unsigned i = 0; i < s.max_slices && i < 4; ++i)
                total += __builtin_popcount(s.subslice_masks[i]);
            *gp->value = total;
            return 0;
        }
        case I915_PARAM_EU_TOTAL: *gp->value = (int)s.eu_total; return 0;
        case I915_PARAM_NUM_FENCES_AVAIL:
        case I915_PARAM_HAS_BLT:
        case I915_PARAM_HAS_BSD:
        case I915_PARAM_HAS_VEBOX:
        case I915_PARAM_HAS_EXEC_CAPTURE:
        case I915_PARAM_HAS_EXEC_TIMELINE_FENCES:
        case I915_PARAM_HAS_USERPTR_PROBE:
        case I915_PARAM_PXP_STATUS:
        case I915_PARAM_PERF_REVISION: *gp->value = 0; return 0;
        default: return fail(EINVAL);
    }
}

static int i915_query_topology(struct drm_i915_query_item *item,
                               const struct user_gpu_intel_status *s) {
    if (item->flags) {
        item->length = -EINVAL;
        return 0;
    }
    uint32_t slice_bytes = (s->max_slices + 7u) / 8u;
    uint32_t ss_stride = (s->max_subslices + 7u) / 8u;
    uint32_t eu_stride = (s->max_eus_per_subslice + 7u) / 8u;
    uint32_t ss_bytes = s->max_slices * ss_stride;
    uint32_t eu_bytes = s->max_slices * s->max_subslices * eu_stride;
    int32_t len = (int32_t)(sizeof(struct drm_i915_query_topology_info) + slice_bytes + ss_bytes +
                            eu_bytes);
    if (item->length == 0) {
        item->length = len;
        return 0;
    }
    if (item->length < len || !item->data_ptr) {
        item->length = -EINVAL;
        return 0;
    }
    struct drm_i915_query_topology_info *info = (void *)(uintptr_t)item->data_ptr;
    memset(info, 0, (size_t)len);
    info->max_slices = (uint16_t)s->max_slices;
    info->max_subslices = (uint16_t)s->max_subslices;
    info->max_eus_per_subslice = (uint16_t)s->max_eus_per_subslice;
    info->subslice_offset = (uint16_t)slice_bytes;
    info->subslice_stride = (uint16_t)ss_stride;
    info->eu_offset = (uint16_t)(slice_bytes + ss_bytes);
    info->eu_stride = (uint16_t)eu_stride;
    info->data[0] = (uint8_t)s->slice_mask;
    for (unsigned i = 0; i < s->max_slices && i < 4; ++i)
        info->data[info->subslice_offset + i * ss_stride] = s->subslice_masks[i];
    for (unsigned i = 0; i < s->max_slices * s->max_subslices && i < 16; ++i)
        info->data[info->eu_offset + i * eu_stride] = s->eu_masks[i];
    item->length = len;
    return 0;
}

static int i915_query(struct drm_i915_query *q) {
    if (q->flags || (q->num_items && !q->items_ptr)) return fail(EINVAL);
    struct user_gpu_intel_status s;
    if (intel_status(&s)) return -1;
    struct drm_i915_query_item *items = (void *)(uintptr_t)q->items_ptr;
    for (uint32_t i = 0; i < q->num_items; ++i) {
        struct drm_i915_query_item *item = &items[i];
        switch (item->query_id) {
            case DRM_I915_QUERY_TOPOLOGY_INFO: i915_query_topology(item, &s); break;
            case DRM_I915_QUERY_ENGINE_INFO: {
                int32_t len = (int32_t)(sizeof(struct drm_i915_query_engine_info) +
                                        sizeof(struct drm_i915_engine_info));
                if (item->flags) {
                    item->length = -EINVAL;
                } else if (item->length == 0) {
                    item->length = len;
                } else if (item->length < len || !item->data_ptr) {
                    item->length = -EINVAL;
                } else {
                    struct drm_i915_query_engine_info *info = (void *)(uintptr_t)item->data_ptr;
                    memset(info, 0, (size_t)len);
                    info->num_engines = 1;
                    info->engines[0].engine.engine_class = I915_ENGINE_CLASS_RENDER;
                    info->engines[0].engine.engine_instance = 0;
                    item->length = len;
                }
                break;
            }
            case DRM_I915_QUERY_MEMORY_REGIONS: {
                int32_t len = (int32_t)(sizeof(struct drm_i915_query_memory_regions) +
                                        sizeof(struct drm_i915_memory_region_info));
                if (item->flags) {
                    item->length = -EINVAL;
                } else if (item->length == 0) {
                    item->length = len;
                } else if (item->length < len || !item->data_ptr) {
                    item->length = -EINVAL;
                } else {
                    struct drm_i915_query_memory_regions *info = (void *)(uintptr_t)item->data_ptr;
                    memset(info, 0, (size_t)len);
                    info->num_regions = 1;
                    info->regions[0].region.memory_class = I915_MEMORY_CLASS_SYSTEM;
                    info->regions[0].region.memory_instance = 0;
                    info->regions[0].probed_size = USER_GPU_INTEL_PAGE_MAX;
                    info->regions[0].unallocated_size = (uint64_t)-1LL;
                    item->length = len;
                }
                break;
            }
            default: item->length = -EINVAL; break;
        }
    }
    return 0;
}

static int i915_gem_create_common(struct file *file, uint64_t size, uint32_t *out_handle) {
    if (!size || size > USER_GPU_INTEL_BUFFER_MAX) return fail(EINVAL);
    unsigned handle = reserve(file);
    if (!handle) return -1;
    struct user_gpu_intel_buffer k = {(uint32_t)size, 0, 0};
    int result = sos2_gpu(USER_GPU_INTEL_NEW, address(&k));
    pthread_mutex_lock(&lock);
    if (result < 0) release_handle(handle);
    else {
        objects[handle].kernel = k.handle;
        objects[handle].size = (uint32_t)size;
        objects[handle].mapping = (void *)(uintptr_t)k.address;
    }
    pthread_mutex_unlock(&lock);
    if (result < 0) return fail_sos2(result);
    *out_handle = handle;
    return 0;
}

static int i915_mmap_offset(struct object *o, uint32_t handle, void *argument) {
    (void)o;
    struct drm_i915_gem_mmap_offset *m = argument;
    m->offset = (uint64_t)handle * PAGE;
    return 0;
}

static int i915_get_tiling(struct object *o, uint32_t handle, void *argument) {
    (void)handle;
    struct drm_i915_gem_get_tiling *t = argument;
    t->tiling_mode = o->tiling_mode;
    t->swizzle_mode = I915_BIT_6_SWIZZLE_NONE;
    t->phys_swizzle_mode = I915_BIT_6_SWIZZLE_NONE;
    return 0;
}

static int i915_set_tiling(struct object *o, uint32_t handle, void *argument) {
    (void)handle;
    struct drm_i915_gem_set_tiling *t = argument;
    o->tiling_mode = t->tiling_mode;
    o->stride = t->stride;
    t->swizzle_mode = I915_BIT_6_SWIZZLE_NONE;
    return 0;
}

static int i915_madvise(struct object *o, uint32_t handle, void *argument) {
    (void)o;
    (void)handle;
    ((struct drm_i915_gem_madvise *)argument)->retained = 1;
    return 0;
}

static int i915_gem_wait(struct object *o, uint32_t handle, void *argument) {
    (void)handle;
    struct drm_i915_gem_wait *w = argument;
    uint32_t kernel = o->kernel;
    int64_t timeout_ns = w->timeout_ns;
    pthread_mutex_unlock(&lock);
    int64_t abs_ns;
    if (timeout_ns < 0) abs_ns = INT64_MAX;
    else if (timeout_ns == 0) abs_ns = 0;
    else {
        int64_t now = monotonic_ns();
        abs_ns = (timeout_ns > INT64_MAX - now) ? INT64_MAX : now + timeout_ns;
    }
    int r = intel_wait_abs_ns(0, kernel, abs_ns);
    pthread_mutex_lock(&lock);
    return r;
}

static int i915_gem_busy(struct object *o, uint32_t handle, void *argument) {
    (void)handle;
    struct drm_i915_gem_busy *b = argument;
    uint32_t kernel = o->kernel;
    pthread_mutex_unlock(&lock);
    int r = intel_wait_us(0, kernel, 0);
    pthread_mutex_lock(&lock);
    if (!r) {
        b->busy = 0;
        return 0;
    }
    if (errno == ETIMEDOUT) {
        b->busy = 1;
        return 0;
    }
    return -1;
}

static int i915_execbuffer2(struct file *file, struct drm_i915_gem_execbuffer2 *eb) {
    if (!eb->buffer_count || eb->buffer_count > USER_GPU_INTEL_OBJECT_MAX || !eb->buffers_ptr)
        return fail(EINVAL);
    const struct drm_i915_gem_exec_fence *fences = NULL;
    uint32_t fence_count = 0;
    if ((eb->flags & I915_EXEC_FENCE_ARRAY) && eb->num_cliprects) {
        if (!eb->cliprects_ptr) return fail(EFAULT);
        fences = (const void *)(uintptr_t)eb->cliprects_ptr;
        fence_count = eb->num_cliprects;
    }

    const struct drm_i915_gem_exec_object2 *objs = (const void *)(uintptr_t)eb->buffers_ptr;
    struct user_gpu_intel_object *kobjs = malloc((size_t)eb->buffer_count * sizeof(*kobjs));
    if (!kobjs) return fail(ENOMEM);

    uint32_t batch_idx = (eb->flags & I915_EXEC_BATCH_FIRST) ? 0u : eb->buffer_count - 1u;
    uint32_t batch_cap = 0;
    int err = 0;
    pthread_mutex_lock(&lock);
    for (uint32_t i = 0; i < eb->buffer_count; ++i) {
        struct object *o = find(file, objs[i].handle);
        if (!o) {
            err = ENOENT;
            break;
        }
        kobjs[i] = (struct user_gpu_intel_object){
            .handle = o->kernel,
            .flags = (objs[i].flags & EXEC_OBJECT_WRITE) ? USER_GPU_INTEL_OBJ_WRITE : 0u,
            .gpu_address = objs[i].offset,
        };
        if (i == batch_idx) batch_cap = pages(o->size);
    }
    for (uint32_t i = 0; !err && i < fence_count; ++i) {
        uint32_t h = fences[i].handle;
        if (!h || h > SYNCOBJS || syncobjs[h].owner != file) {
            err = ENOENT;
            break;
        }
        if ((fences[i].flags & I915_EXEC_FENCE_WAIT) && !syncobjs[h].signaled &&
            !syncobjs[h].fence) {
            err = EINVAL;
            break;
        }
    }
    pthread_mutex_unlock(&lock);
    if (err) {
        free(kobjs);
        return fail(err);
    }

    uint32_t batch_len = eb->batch_len;
    if (!batch_len) {
        if (eb->batch_start_offset >= batch_cap) {
            free(kobjs);
            return fail(EINVAL);
        }
        batch_len = (batch_cap - eb->batch_start_offset) & ~3u;
        if (!batch_len) {
            free(kobjs);
            return fail(EINVAL);
        }
    }
    struct user_gpu_intel_submit sub = {
        .ctx_id = (uint32_t)eb->rsvd1,
        .batch_handle = kobjs[batch_idx].handle,
        .batch_offset = eb->batch_start_offset,
        .batch_len = batch_len,
        .objects = address(kobjs),
        .object_count = eb->buffer_count,
    };
    store_barrier();
    int result;
    while ((result = sos2_gpu(USER_GPU_INTEL_SUBMIT, address(&sub))) == -EAGAIN) {
        struct user_gpu_intel_status status;
        int asked = sos2_gpu(USER_GPU_INTEL_STATUS, address(&status));
        if (asked < 0) {
            result = asked;
            break;
        }
        uint32_t next = status.retired + 1u;
        if (!next) next = 1u;
        (void)intel_wait_us(next, 0, 1000000);
    }
    free(kobjs);
    if (result < 0) return fail_sos2(result);

    if (fence_count) {
        pthread_mutex_lock(&lock);
        for (uint32_t i = 0; i < fence_count; ++i) {
            if (!(fences[i].flags & I915_EXEC_FENCE_SIGNAL)) continue;
            uint32_t h = fences[i].handle;
            if (h && h <= SYNCOBJS && syncobjs[h].owner == file) {
                syncobjs[h].signaled = false;
                syncobjs[h].fence = sub.fence;
            }
        }
        pthread_mutex_unlock(&lock);
    }
    return 0;
}

static int i915_ioctl(struct file *file, unsigned long request, void *argument) {
    if (request == DRM_IOCTL_SYNCOBJ_CREATE) return syncobj_create(file, argument);
    if (request == DRM_IOCTL_SYNCOBJ_DESTROY) return syncobj_destroy(file, argument);
    if (request == DRM_IOCTL_SYNCOBJ_RESET) return syncobj_reset_or_signal(file, argument, false);
    if (request == DRM_IOCTL_SYNCOBJ_SIGNAL) return syncobj_reset_or_signal(file, argument, true);
    if (request == DRM_IOCTL_SYNCOBJ_WAIT) return syncobj_wait(file, argument);

    if (IOCGROUP(request) != DRM_IOCTL_BASE) return fail(EINVAL);
    unsigned number = request & 0xffu;
    if (number < DRM_COMMAND_BASE) return fail(EINVAL);
    switch (number - DRM_COMMAND_BASE) {
        case DRM_I915_GETPARAM: return i915_get_param(argument);
        case DRM_I915_QUERY: return i915_query(argument);
        case DRM_I915_GEM_GET_APERTURE: {
            struct drm_i915_gem_get_aperture *a = argument;
            struct user_gpu_intel_status s;
            if (intel_status(&s)) return -1;
            a->aper_size = s.gtt_size;
            a->aper_available_size = s.gtt_size;
            return 0;
        }
        case DRM_I915_GEM_CREATE: {
            struct drm_i915_gem_create *c = argument;
            return i915_gem_create_common(file, c->size, &c->handle);
        }
        case DRM_I915_GEM_CREATE_EXT: {
            struct drm_i915_gem_create_ext *c = argument;
            return i915_gem_create_common(file, c->size, &c->handle);
        }
        case DRM_I915_GEM_MMAP_GTT: /* same command slot as DRM_IOCTL_I915_GEM_MMAP_OFFSET */
            if (request != DRM_IOCTL_I915_GEM_MMAP_OFFSET &&
                request != DRM_IOCTL_I915_GEM_MMAP_GTT)
                return fail(EINVAL);
            return object_call(file, ((struct drm_i915_gem_mmap_offset *)argument)->handle,
                               i915_mmap_offset, argument);
        case DRM_I915_GEM_SET_TILING:
            return object_call(file, ((struct drm_i915_gem_set_tiling *)argument)->handle,
                               i915_set_tiling, argument);
        case DRM_I915_GEM_GET_TILING:
            return object_call(file, ((struct drm_i915_gem_get_tiling *)argument)->handle,
                               i915_get_tiling, argument);
        case DRM_I915_GEM_SET_DOMAIN:
        case DRM_I915_GEM_SET_CACHING: return 0;
        case DRM_I915_GEM_GET_CACHING:
            ((struct drm_i915_gem_caching *)argument)->caching = I915_CACHING_CACHED;
            return 0;
        case DRM_I915_GEM_MADVISE:
            return object_call(file, ((struct drm_i915_gem_madvise *)argument)->handle, i915_madvise,
                               argument);
        case DRM_I915_GEM_WAIT:
            return object_call(file, ((struct drm_i915_gem_wait *)argument)->bo_handle,
                               i915_gem_wait, argument);
        case DRM_I915_GEM_BUSY:
            return object_call(file, ((struct drm_i915_gem_busy *)argument)->handle, i915_gem_busy,
                               argument);
        case DRM_I915_GEM_USERPTR: return fail(ENODEV);
        case DRM_I915_GEM_CONTEXT_CREATE: {
            if (request == DRM_IOCTL_I915_GEM_CONTEXT_CREATE_EXT) return fail(EINVAL);
            if (request != DRM_IOCTL_I915_GEM_CONTEXT_CREATE) return fail(EINVAL);
            struct drm_i915_gem_context_create *c = argument;
            int id = sos2_gpu(USER_GPU_INTEL_CONTEXT_NEW, 0);
            if (id < 0) return fail_sos2(id);
            c->ctx_id = (uint32_t)id;
            if (id > 0 && id <= 31) {
                pthread_mutex_lock(&lock);
                file->intel_ctxs |= 1u << id;
                pthread_mutex_unlock(&lock);
            }
            return 0;
        }
        case DRM_I915_GEM_CONTEXT_DESTROY: {
            const struct drm_i915_gem_context_destroy *d = argument;
            bool owned = false;
            pthread_mutex_lock(&lock);
            if (d->ctx_id > 0 && d->ctx_id <= 31 && (file->intel_ctxs & (1u << d->ctx_id))) {
                file->intel_ctxs &= ~(1u << d->ctx_id);
                owned = true;
            }
            pthread_mutex_unlock(&lock);
            if (!owned) return fail(ENOENT);
            int r = sos2_gpu(USER_GPU_INTEL_CONTEXT_DEL, d->ctx_id);
            return r < 0 ? fail_sos2(r) : 0;
        }
        case DRM_I915_GEM_CONTEXT_GETPARAM: {
            struct drm_i915_gem_context_param *p = argument;
            switch (p->param) {
                case I915_CONTEXT_PARAM_GTT_SIZE: p->value = 1ull << 48; return 0;
                case I915_CONTEXT_PARAM_VM: p->value = 1; return 0;
                case I915_CONTEXT_PARAM_PROTECTED_CONTENT:
                case I915_CONTEXT_PARAM_RECOVERABLE:
                case I915_CONTEXT_PARAM_PRIORITY: p->value = 0; return 0;
                default: return fail(EINVAL);
            }
        }
        case DRM_I915_GEM_CONTEXT_SETPARAM: {
            const struct drm_i915_gem_context_param *p = argument;
            switch (p->param) {
                case I915_CONTEXT_PARAM_PRIORITY:
                case I915_CONTEXT_PARAM_RECOVERABLE:
                case I915_CONTEXT_PARAM_BANNABLE:
                case I915_CONTEXT_PARAM_VM: return 0;
                default: return fail(EINVAL);
            }
        }
        case DRM_I915_GEM_EXECBUFFER2: return i915_execbuffer2(file, argument);
        case DRM_I915_GET_RESET_STATS: {
            struct drm_i915_reset_stats *rs = argument;
            struct user_gpu_intel_status s;
            if (intel_status(&s)) return -1;
            rs->reset_count = s.faults;
            rs->batch_active = s.page_faults;
            rs->batch_pending = 0;
            return 0;
        }
        case DRM_I915_REG_READ: {
            struct drm_i915_reg_read *rr = argument;
            if ((rr->offset & ~1ull) == 0x2358ull) {
                struct user_gpu_intel_status s;
                if (intel_status(&s)) return -1;
                uint64_t ns = (uint64_t)monotonic_ns();
                uint64_t freq = s.timestamp_frequency;
                uint64_t ticks =
                    ((ns / 1000000000ull) * freq + (ns % 1000000000ull) * freq / 1000000000ull) &
                    ((1ull << 36) - 1ull);
                rr->val = (rr->offset & 1ull) ? ticks : ((ticks << 32) | (ticks >> 32));
                return 0;
            }
            return fail(EINVAL);
        }
        default: return fail(EINVAL);
    }
}

static int device_ioctl(void *state, unsigned long request, void *argument) {
    struct file *file = state;
    if (!argument) return fail(EFAULT);
    if (request == DRM_IOCTL_VERSION) return version(argument);
    if (request == DRM_IOCTL_GET_CAP) return get_cap(argument);
    if (request == DRM_IOCTL_GEM_CLOSE) return gem_close(file, argument);
    if (is_intel()) return i915_ioctl(file, request, argument);
    return msm_ioctl(file, request, argument);
}

static void *device_mmap(void *state, size_t length, int prot, int flags, off_t offset) {
    (void)prot;
    (void)flags;
    if (offset < 0 || (offset & (PAGE - 1)) || (uint64_t)offset / PAGE > UINT32_MAX) {
        errno = EINVAL;
        return MAP_FAILED;
    }
    pthread_mutex_lock(&lock);
    struct object *o = find(state, (uint32_t)((uint64_t)offset / PAGE));
    void *result = MAP_FAILED;
    if (!o || !length || length > pages(o->size)) errno = EINVAL;
    else if (o->maps == UINT32_MAX) errno = ENOMEM;
    else {
        ++o->maps;
        result = o->mapping;
    }
    pthread_mutex_unlock(&lock);
    return result;
}

static int device_munmap(void *state, void *where, size_t length) {
    (void)length;
    int mine = 0;
    uint32_t kernel = 0;
    bool close_now = false;
    pthread_mutex_lock(&lock);
    for (unsigned i = 1; i <= high && !mine; ++i) {
        if (objects[i].mapping == where && objects[i].maps &&
            (!state || objects[i].owner == state)) {
            mine = 1;
            if (!--objects[i].maps && objects[i].closed) {
                kernel = objects[i].kernel;
                close_now = true;
                release_handle(i);
            }
        }
    }
    pthread_mutex_unlock(&lock);
    if (close_now) (void)sos2_gpu(close_op(), kernel);
    return mine;
}

static void *device_open(int flags) {
    (void)flags;
    if (!is_adreno() && !is_intel()) {
        errno = ENODEV;
        return NULL;
    }
    struct file *file = calloc(1, sizeof(*file));
    if (!file) errno = ENOMEM;
    return file;
}

static void device_release(void *state) {
    struct file *file = state;
    pthread_mutex_lock(&lock);
    unsigned last = high;
    for (uint32_t i = 1; i <= SYNCOBJS; ++i)
        if (syncobjs[i].owner == file) syncobjs[i] = (struct syncobj){0};
    uint32_t ctx_mask = file->intel_ctxs;
    file->intel_ctxs = 0;
    pthread_mutex_unlock(&lock);

    if (is_intel()) {
        for (uint32_t i = 1; i <= 31; ++i)
            if (ctx_mask & (1u << i)) (void)sos2_gpu(USER_GPU_INTEL_CONTEXT_DEL, i);
    }

    for (unsigned i = 1; i <= last; ++i) {
        pthread_mutex_lock(&lock);
        bool mine = objects[i].owner == state, made = mine && objects[i].mapping;
        bool close_now = false;
        uint32_t kernel = objects[i].kernel;
        if (mine) {
            if (made && objects[i].maps) {
                objects[i].owner = NULL;
                objects[i].closed = true;
            } else {
                release_handle(i);
                close_now = made;
            }
        }
        pthread_mutex_unlock(&lock);
        if (close_now) (void)sos2_gpu(close_op(), kernel);
    }
    free(state);
}

static const struct sos2_device render_node = {RENDER_NODE,  device_open, device_release,
                                               device_ioctl, device_mmap, device_munmap};

__attribute__((constructor)) static void register_render_node(void) {
    (void)sos2_device_register(&render_node);
}

/* No buffer descriptors. */
int drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime) {
    (void)fd;
    (void)handle;
    (void)flags;
    (void)prime;
    return fail(ENOSYS);
}

int drmPrimeFDToHandle(int fd, int prime, uint32_t *handle) {
    (void)fd;
    (void)prime;
    (void)handle;
    return fail(ENOSYS);
}

/* libdrm interface. */
int drmIoctl(int fd, unsigned long request, void *argument) {
    int result;
    do result = ioctl(fd, request, argument);
    while (result == -1 && (errno == EINTR || errno == EAGAIN));
    return result;
}

static bool is_render_node(int fd) {
    struct drm_version v = {0};
    return !drmIoctl(fd, DRM_IOCTL_VERSION, &v);
}

drmVersionPtr drmGetVersion(int fd) {
    char name[32] = {0}, date[8] = {0}, desc[64] = {0};
    struct drm_version v = {.name_len = sizeof(name) - 1,
                            .name = name,
                            .date_len = sizeof(date) - 1,
                            .date = date,
                            .desc_len = sizeof(desc) - 1,
                            .desc = desc};
    if (drmIoctl(fd, DRM_IOCTL_VERSION, &v)) return NULL;
    drmVersionPtr out = calloc(1, sizeof(*out));
    if (!out) return NULL;
    out->version_major = v.version_major;
    out->version_minor = v.version_minor;
    out->version_patchlevel = v.version_patchlevel;
    out->name = strdup(name);
    out->date = strdup(date);
    out->desc = strdup(desc);
    if (!out->name || !out->date || !out->desc) {
        drmFreeVersion(out);
        return NULL;
    }
    out->name_len = strlen(name);
    out->date_len = strlen(date);
    out->desc_len = strlen(desc);
    return out;
}

void drmFreeVersion(drmVersionPtr v) {
    if (!v) return;
    free(v->name);
    free(v->date);
    free(v->desc);
    free(v);
}

int drmGetCap(int fd, uint64_t capability, uint64_t *value) {
    struct drm_get_cap c = {capability, 0};
    int result = drmIoctl(fd, DRM_IOCTL_GET_CAP, &c);
    if (!result) *value = c.value;
    return result;
}

int drmCommandWriteRead(int fd, unsigned long index, void *data, unsigned long size) {
    unsigned long request =
        DRM_IOC(DRM_IOC_READWRITE, DRM_IOCTL_BASE, DRM_COMMAND_BASE + index, size);
    return drmIoctl(fd, request, data) ? -errno : 0;
}

int drmCommandWrite(int fd, unsigned long index, void *data, unsigned long size) {
    unsigned long request = DRM_IOC(DRM_IOC_WRITE, DRM_IOCTL_BASE, DRM_COMMAND_BASE + index, size);
    return drmIoctl(fd, request, data) ? -errno : 0;
}

static void adreno_compatible(char out[18]) {
    static const char hex[] = "0123456789abcdef";
    struct user_gpu_adreno_status s = {0};
    (void)sos2_gpu(USER_GPU_ADRENO_STATUS, address(&s));
    memcpy(out, "qcom,adreno-", 12);
    for (unsigned i = 0; i < 4; ++i)
        out[12 + i + (i == 3)] = hex[(s.chip_id >> (24 - 8 * i)) & 15];
    out[15] = '.';
    out[17] = 0;
}

static drmDevicePtr new_adreno_device(void) {
    char compatible[18];
    adreno_compatible(compatible);
    const char *name = "adreno";

    struct block {
        drmDevice device;
        char *nodes[DRM_NODE_MAX];
        char node[sizeof(RENDER_NODE)];
        drmPlatformBusInfo bus;
        drmPlatformDeviceInfo info;
        char *compatible[2];
        char compatible_name[32];
    } *b = calloc(1, sizeof(struct block));

    if (!b) return NULL;
    memcpy(b->node, RENDER_NODE, sizeof(RENDER_NODE));
    b->nodes[DRM_NODE_RENDER] = b->node;
    memcpy(b->bus.fullname, name, strlen(name) + 1);
    memcpy(b->compatible_name, compatible, strlen(compatible) + 1);
    b->compatible[0] = b->compatible_name;
    b->info.compatible = b->compatible;
    b->device.nodes = b->nodes;
    b->device.available_nodes = 1 << DRM_NODE_RENDER;
    b->device.bustype = DRM_BUS_PLATFORM;
    b->device.businfo.platform = &b->bus;
    b->device.deviceinfo.platform = &b->info;
    return &b->device;
}

static drmDevicePtr new_intel_device(void) {
    struct user_gpu_intel_status s = {0};
    if (sos2_gpu(USER_GPU_INTEL_STATUS, address(&s)) < 0) return NULL;

    struct block {
        drmDevice device;
        char *nodes[DRM_NODE_MAX];
        char node[sizeof(RENDER_NODE)];
        drmPciBusInfo bus;
        drmPciDeviceInfo info;
    } *b = calloc(1, sizeof(struct block));

    if (!b) return NULL;
    memcpy(b->node, RENDER_NODE, sizeof(RENDER_NODE));
    b->nodes[DRM_NODE_RENDER] = b->node;
    b->bus = (drmPciBusInfo){.domain = 0, .bus = 0, .dev = 2, .func = 0};
    b->info = (drmPciDeviceInfo){
        .vendor_id = (uint16_t)s.vendor_id,
        .device_id = (uint16_t)s.device_id,
        .subvendor_id = (uint16_t)s.vendor_id,
        .subdevice_id = (uint16_t)s.device_id,
        .revision_id = (uint8_t)s.revision,
    };
    b->device.nodes = b->nodes;
    b->device.available_nodes = 1 << DRM_NODE_RENDER;
    b->device.bustype = DRM_BUS_PCI;
    b->device.businfo.pci = &b->bus;
    b->device.deviceinfo.pci = &b->info;
    return &b->device;
}

static drmDevicePtr new_device(void) {
    if (is_adreno()) return new_adreno_device();
    if (is_intel()) return new_intel_device();
    return NULL;
}

int drmGetDevices2(uint32_t flags, drmDevicePtr devices[], int max) {
    (void)flags;
    if (!is_adreno() && !is_intel()) return 0;
    if (!devices || max < 1) return 1;
    devices[0] = new_device();
    return devices[0] ? 1 : -ENOMEM;
}

int drmGetDevices(drmDevicePtr devices[], int max) { return drmGetDevices2(0, devices, max); }

int drmGetDevice2(int fd, uint32_t flags, drmDevicePtr *device) {
    (void)flags;
    if (!device) return -EINVAL;
    if (!is_render_node(fd)) return -ENODEV;
    *device = new_device();
    return *device ? 0 : -ENOMEM;
}

int drmGetDevice(int fd, drmDevicePtr *device) { return drmGetDevice2(fd, 0, device); }

int drmGetDeviceFromDevId(dev_t id, uint32_t flags, drmDevicePtr *device) {
    (void)id;
    (void)flags;
    (void)device;
    return -ENODEV;
}

void drmFreeDevice(drmDevicePtr *device) {
    if (!device) return;
    free(*device);
    *device = NULL;
}

void drmFreeDevices(drmDevicePtr devices[], int count) {
    for (int i = 0; devices && i < count; ++i) drmFreeDevice(&devices[i]);
}

int drmDevicesEqual(drmDevicePtr a, drmDevicePtr b) {
    if (!a || !b || a->bustype != b->bustype) return 0;
    if (a->bustype == DRM_BUS_PLATFORM)
        return !strcmp(a->businfo.platform->fullname, b->businfo.platform->fullname);
    if (a->bustype == DRM_BUS_PCI)
        return !memcmp(a->businfo.pci, b->businfo.pci, sizeof(drmPciBusInfo));
    return 0;
}

char *drmGetDeviceNameFromFd2(int fd) { return is_render_node(fd) ? strdup(RENDER_NODE) : NULL; }

char *drmGetRenderDeviceNameFromFd(int fd) { return drmGetDeviceNameFromFd2(fd); }

char *drmGetPrimaryDeviceNameFromFd(int fd) {
    (void)fd;
    return NULL;
}

int drmGetNodeTypeFromFd(int fd) { return is_render_node(fd) ? DRM_NODE_RENDER : -1; }

int drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle) {
    struct drm_syncobj_create arg = {.flags = flags};
    if (drmIoctl(fd, DRM_IOCTL_SYNCOBJ_CREATE, &arg)) return -errno;
    *handle = arg.handle;
    return 0;
}

int drmSyncobjDestroy(int fd, uint32_t handle) {
    struct drm_syncobj_destroy arg = {.handle = handle};
    return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &arg) ? -errno : 0;
}

int drmSyncobjHandleToFD(int fd, uint32_t handle, int *out) {
    (void)fd;
    (void)handle;
    (void)out;
    return fail(ENOSYS);
}

int drmSyncobjFDToHandle(int fd, int in, uint32_t *handle) {
    (void)fd;
    (void)in;
    (void)handle;
    return fail(ENOSYS);
}

int drmSyncobjImportSyncFile(int fd, uint32_t handle, int in) {
    (void)fd;
    (void)handle;
    (void)in;
    return fail(ENOSYS);
}

int drmSyncobjExportSyncFile(int fd, uint32_t handle, int *out) {
    (void)fd;
    (void)handle;
    (void)out;
    return fail(ENOSYS);
}

int drmSyncobjWait(int fd, uint32_t *handles, unsigned count, int64_t timeout, unsigned flags,
                   uint32_t *first) {
    struct drm_syncobj_wait arg = {
        .handles = (uintptr_t)handles,
        .timeout_nsec = timeout,
        .count_handles = count,
        .flags = flags,
    };
    if (drmIoctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &arg)) return -errno;
    if (first) *first = arg.first_signaled;
    return 0;
}

int drmSyncobjReset(int fd, const uint32_t *handles, uint32_t count) {
    struct drm_syncobj_array arg = {.handles = (uintptr_t)handles, .count_handles = count};
    return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_RESET, &arg) ? -errno : 0;
}

int drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t count) {
    struct drm_syncobj_array arg = {.handles = (uintptr_t)handles, .count_handles = count};
    return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_SIGNAL, &arg) ? -errno : 0;
}

int drmSyncobjTimelineSignal(int fd, const uint32_t *handles, uint64_t *points, uint32_t count) {
    (void)fd;
    (void)handles;
    (void)points;
    (void)count;
    return fail(ENOSYS);
}

int drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points, unsigned count,
                           int64_t timeout, unsigned flags, uint32_t *first) {
    (void)fd;
    (void)handles;
    (void)points;
    (void)count;
    (void)timeout;
    (void)flags;
    (void)first;
    return fail(ENOSYS);
}

int drmSyncobjQuery2(int fd, uint32_t *handles, uint64_t *points, uint32_t count, uint32_t flags) {
    (void)fd;
    (void)handles;
    (void)points;
    (void)count;
    (void)flags;
    return fail(ENOSYS);
}

int drmSyncobjTransfer(int fd, uint32_t dst, uint64_t dst_point, uint32_t src, uint64_t src_point,
                       uint32_t flags) {
    (void)fd;
    (void)dst;
    (void)dst_point;
    (void)src;
    (void)src_point;
    (void)flags;
    return fail(ENOSYS);
}
