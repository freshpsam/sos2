/* libdrm for SOS2: the libdrm functions Mesa calls in the GL library (code of
 * Mesa's that the link drops names more), and a render node,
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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sos2/system.h>
#include <xf86drm.h>
#include <msm_drm.h>
#include <i915_drm.h>

#define RENDER_NODE "/dev/dri/renderD128"
#define OBJECTS     USER_GPU_HANDLE_MAX
#define PAGE        4096u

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
/* By handle, from 1; none is free below syncobj_hint. The table grows: Mesa
 * makes one for each batch and keeps it while a buffer that the batch was the
 * last to use lives. */
static struct syncobj *syncobjs;
static uint32_t syncobj_count, syncobj_hint = 1;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static bool slot_in_use(const struct object *o) { return o->owner || o->maps; }

static int fail(int error) {
    errno = error;
    return -1;
}

static uint32_t pages(uint32_t size) { return (size + PAGE - 1) & ~(PAGE - 1); }

static uintptr_t address(const void *p) { return (uintptr_t)p; }

/* A SYS_GPU operation, with errno and -1 for its errors. */
static int gpu(unsigned operation, uintptr_t argument) {
    int result = sos2_gpu(operation, argument);
    return result < 0 ? fail(-result) : result;
}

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

/* A request on a buffer object, whose handle comes first in every one. */
static int object_call(struct file *file, int (*call)(struct object *, void *), void *argument) {
    pthread_mutex_lock(&lock);
    struct object *o = find(file, *(const uint32_t *)argument);
    int result = o ? call(o, argument) : fail(ENOENT);
    pthread_mutex_unlock(&lock);
    return result;
}

/* Memory is never taken back. msm's request is the same. */
static int gem_madvise(struct object *, void *argument) {
    ((struct drm_i915_gem_madvise *)argument)->retained = 1;
    return 0;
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
    return gpu(USER_GPU_CLOSE, kernel);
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

static int64_t monotonic_ns(void) {
    return (int64_t)sos2_clock(USER_CLOCK_MONOTONIC) * 1000;
}

/* Waits for a fence, or with fence 0 for a buffer's last job, until a time
 * of the monotonic clock (0: does not wait), when it fails with ETIMEDOUT. */
static int wait_until(uint32_t fence, uint32_t handle, int64_t deadline_ns) {
    for (;;) {
        int64_t left = deadline_ns <= 0 ? 0 : deadline_ns - monotonic_ns();
        uint64_t us = left <= 0 ? 0 : ((uint64_t)left + 999) / 1000;
        struct user_gpu_wait w = {fence, handle, us < UINT32_MAX ? (uint32_t)us : UINT32_MAX - 1};
        int result = gpu(USER_GPU_WAIT, address(&w));
        if (!result || errno != ETIMEDOUT || us <= w.timeout_us) return result;
    }
}

/* Submits a job, waiting for the oldest one while the queue is full. */
static int submit(void *job) {
    store_barrier();
    int result;
    while ((result = sos2_gpu(USER_GPU_SUBMIT, address(job))) == -EAGAIN) {
        union {
            struct user_gpu_adreno_status adreno;
            struct user_gpu_intel_status intel;
        } s;
        int asked = sos2_gpu(USER_GPU_STATUS, address(&s));
        if (asked < 0) return asked;
        uint32_t next = (is_intel() ? s.intel.retired : s.adreno.retired) + 1;
        (void)wait_until(next ? next : 1, 0, monotonic_ns() + 1000000000);
    }
    return result;
}

/* Makes a buffer object of a size that the caller has checked. */
static int new_object(struct file *file, uint64_t size, uint32_t *out) {
    unsigned handle = reserve(file);
    if (!handle) return -1;
    struct user_gpu_buffer k = {(uint32_t)size, 0, 0};
    int result = sos2_gpu(USER_GPU_NEW, address(&k));
    pthread_mutex_lock(&lock);
    if (result < 0) release_handle(handle);
    else {
        objects[handle].kernel = k.handle;
        objects[handle].size = (uint32_t)size;
        objects[handle].mapping = (void *)(uintptr_t)k.address;
    }
    pthread_mutex_unlock(&lock);
    if (result < 0) return fail(-result);
    *out = handle;
    return 0;
}

/* --- Adreno (msm) backend --- */

static int msm_wait(uint32_t fence, uint32_t handle, const struct drm_msm_timespec *t) {
    if (t->tv_nsec < 0 || t->tv_nsec >= 1000000000) return fail(EINVAL);
    int64_t deadline = t->tv_sec < 0 ? 0 : t->tv_sec >= INT64_MAX / 1000000000 ? INT64_MAX
                                         : t->tv_sec * 1000000000 + t->tv_nsec;
    return wait_until(fence, handle, deadline);
}

static int msm_get_param(struct drm_msm_param *p) {
    struct user_gpu_adreno_status s;
    if (p->pipe != MSM_PIPE_3D0) return fail(EINVAL);
    if (gpu(USER_GPU_STATUS, address(&s))) return -1;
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
    return new_object(file, n->size, &n->handle);
}

static int msm_gem_info(struct object *o, void *argument) {
    struct drm_msm_gem_info *i = argument;
    switch (i->info) {
        case MSM_INFO_GET_OFFSET: i->value = (uint64_t)(o - objects) * PAGE; return 0;
        case MSM_INFO_GET_IOVA: i->value = (uintptr_t)o->mapping; return 0;
        case MSM_INFO_GET_FLAGS: i->value = 0; return 0;
        case MSM_INFO_SET_NAME: return 0;
        case MSM_INFO_GET_NAME: i->len = 0; return 0;
        default: return fail(EINVAL);
    }
}

static int msm_cpu_prep(struct object *o, void *argument) {
    const struct drm_msm_gem_cpu_prep *p = argument;
    if (p->op & ~(uint32_t)MSM_PREP_FLAGS) return fail(EINVAL);
    bool poll = (p->op & MSM_PREP_NOSYNC) != 0;
    uint32_t kernel = o->kernel;
    pthread_mutex_unlock(&lock);
    int result = poll ? wait_until(0, kernel, 0) : msm_wait(0, kernel, &p->timeout);
    if (result && poll && errno == ETIMEDOUT) errno = EBUSY;
    pthread_mutex_lock(&lock);
    return result;
}

static int msm_submit_job(const struct drm_msm_gem_submit_cmd *cmds, uint32_t count,
                          const uint32_t *handles, uint32_t buffers, uint32_t *fence) {
    struct user_gpu_adreno_command commands[USER_GPU_ADRENO_COMMAND_MAX];
    for (uint32_t i = 0; i < count; ++i)
        commands[i] = (struct user_gpu_adreno_command){handles[cmds[i].submit_idx],
                                                       cmds[i].submit_offset, cmds[i].size};
    struct user_gpu_adreno_submit k = {address(commands), address(handles), count, buffers, 0};
    int result = submit(&k);
    *fence = k.fence;
    return result;
}

static int msm_gem_submit(struct file *file, struct drm_msm_gem_submit *s) {
    const uint32_t allowed = MSM_PIPE_ID_MASK | MSM_SUBMIT_NO_IMPLICIT | MSM_SUBMIT_FENCE_FD_IN;
    if ((s->flags & MSM_PIPE_ID_MASK) != MSM_PIPE_3D0 || (s->flags & ~allowed) ||
        s->nr_in_syncobjs || s->nr_out_syncobjs || !s->nr_cmds ||
        s->nr_bos > USER_GPU_HANDLE_MAX || !valid_queue(file, s->queueid))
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
            return fail(-result);
        }
        fence = job_fence;
        done += count;
    }
    free(handles);
    s->fence = fence;
    s->fence_fd = -1;
    return 0;
}

/* freedreno's requests differ in direction from msm_drm.h's, so these are
 * told apart by number and size. */
#define MSM(command, type) ((DRM_COMMAND_BASE + DRM_MSM_##command) | sizeof(type) << 8)

static int msm_ioctl(struct file *file, unsigned long request, void *argument) {
    if (IOCGROUP(request) != DRM_IOCTL_BASE) return fail(EINVAL);
    switch ((request & 0xff) | IOCPARM_LEN(request) << 8) {
        case MSM(GET_PARAM, struct drm_msm_param): return msm_get_param(argument);
        case MSM(SET_PARAM, struct drm_msm_param): {
            const struct drm_msm_param *p = argument;
            return p->param == MSM_PARAM_COMM || p->param == MSM_PARAM_CMDLINE ? 0 : fail(EINVAL);
        }
        case MSM(GEM_NEW, struct drm_msm_gem_new): return msm_gem_new(file, argument);
        case MSM(GEM_INFO, struct drm_msm_gem_info):
            return object_call(file, msm_gem_info, argument);
        case MSM(GEM_CPU_PREP, struct drm_msm_gem_cpu_prep):
            return object_call(file, msm_cpu_prep, argument);
        case MSM(GEM_CPU_FINI, struct drm_msm_gem_cpu_fini): return 0;
        case MSM(GEM_SUBMIT, struct drm_msm_gem_submit): return msm_gem_submit(file, argument);
        case MSM(WAIT_FENCE, struct drm_msm_wait_fence): {
            const struct drm_msm_wait_fence *w = argument;
            if (!valid_queue(file, w->queueid)) return fail(EINVAL);
            return w->fence ? msm_wait(w->fence, 0, &w->timeout) : 0;
        }
        case MSM(GEM_MADVISE, struct drm_msm_gem_madvise):
            return object_call(file, gem_madvise, argument);
        case MSM(SUBMITQUEUE_NEW, struct drm_msm_submitqueue): {
            struct drm_msm_submitqueue *q = argument;
            if (q->flags & ~(uint32_t)MSM_SUBMITQUEUE_ALLOW_PREEMPT || q->prio) return fail(EINVAL);
            q->id = __atomic_add_fetch(&file->queues, 1, __ATOMIC_RELAXED);
            return 0;
        }
        case MSM(SUBMITQUEUE_CLOSE, uint32_t): return 0;
        case MSM(SUBMITQUEUE_QUERY, struct drm_msm_submitqueue_query): {
            struct drm_msm_submitqueue_query *q = argument;
            struct user_gpu_adreno_status status;
            if (q->param != MSM_SUBMITQUEUE_PARAM_FAULTS || !valid_queue(file, q->id))
                return fail(EINVAL);
            if (!q->data) {
                q->len = sizeof(uint64_t);
                return 0;
            }
            if (q->len < sizeof(uint64_t)) return fail(EINVAL);
            if (gpu(USER_GPU_STATUS, address(&status))) return -1;
            uint64_t faults = status.page_faults;
            memcpy((void *)(uintptr_t)q->data, &faults, sizeof(faults));
            return 0;
        }
        default: return fail(EINVAL);
    }
}

/* --- Intel Gen9 (i915) backend & binary syncobjs --- */

/* As wait_until, with the error that Linux gives here. */
static int intel_wait(uint32_t fence, uint32_t handle, int64_t deadline_ns) {
    int result = wait_until(fence, handle, deadline_ns);
    if (result && errno == ETIMEDOUT) errno = ETIME;
    return result;
}

/* With the lock held, as the next two. */
static struct syncobj *find_syncobj(const struct file *file, uint32_t handle) {
    return handle < syncobj_count && syncobjs[handle].owner == file ? &syncobjs[handle] : NULL;
}

static bool grow_syncobjs(void) {
    uint32_t count = syncobj_count ? 2 * syncobj_count : 512;
    struct syncobj *table = realloc(syncobjs, count * sizeof(*table));
    if (!table) return false;
    memset(table + syncobj_count, 0, (count - syncobj_count) * sizeof(*table));
    syncobjs = table;
    syncobj_count = count;
    return true;
}

static void release_syncobj(uint32_t handle) {
    syncobjs[handle] = (struct syncobj){0};
    if (handle < syncobj_hint) syncobj_hint = handle;
}

static int syncobj_create(struct file *file, struct drm_syncobj_create *arg) {
    pthread_mutex_lock(&lock);
    uint32_t handle = syncobj_hint;
    while (handle < syncobj_count && syncobjs[handle].owner) ++handle;
    bool ok = handle < syncobj_count || grow_syncobjs();
    if (ok) {
        syncobjs[handle] = (struct syncobj){
            .owner = file,
            .signaled = (arg->flags & DRM_SYNCOBJ_CREATE_SIGNALED) != 0,
        };
        syncobj_hint = handle + 1;
        arg->handle = handle;
    }
    pthread_mutex_unlock(&lock);
    return ok ? 0 : fail(ENOMEM);
}

static int syncobj_destroy(struct file *file, const struct drm_syncobj_destroy *arg) {
    pthread_mutex_lock(&lock);
    bool ok = find_syncobj(file, arg->handle);
    if (ok) release_syncobj(arg->handle);
    pthread_mutex_unlock(&lock);
    return ok ? 0 : fail(EINVAL);
}

static int syncobj_reset_or_signal(struct file *file, const struct drm_syncobj_array *arg,
                                   bool signal) {
    if (!arg->count_handles) return 0;
    if (!arg->handles) return fail(EFAULT);
    const uint32_t *handles = (const uint32_t *)(uintptr_t)arg->handles;
    pthread_mutex_lock(&lock);
    for (uint32_t i = 0; i < arg->count_handles; ++i)
        if (!find_syncobj(file, handles[i])) {
            pthread_mutex_unlock(&lock);
            return fail(EINVAL);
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

    /* The job to wait for: of all, the last one; of any, the first. */
    uint32_t fence = 0, of = 0, signaled = arg->count_handles;
    bool known = true, submitted = true;
    pthread_mutex_lock(&lock);
    for (uint32_t i = 0; i < arg->count_handles && known; ++i) {
        const struct syncobj *s = find_syncobj(file, handles[i]);
        if (!s) known = false;
        else if (s->signaled) signaled = i < signaled ? i : signaled;
        else if (!s->fence) submitted = false;
        else {
            int32_t later = (int32_t)(s->fence - fence);
            if (fence && (wait_all ? later <= 0 : later >= 0)) continue;
            fence = s->fence;
            of = i;
        }
    }
    pthread_mutex_unlock(&lock);

    bool wait = wait_all ? fence != 0 : signaled == arg->count_handles;
    if (!known || (wait_all && !submitted) || (wait && !fence)) return fail(EINVAL);
    if (wait && intel_wait(fence, 0, arg->timeout_nsec)) return -1;
    arg->first_signaled = wait_all ? 0 : wait ? of : signaled;
    return 0;
}

static int i915_get_param(struct drm_i915_getparam *gp) {
    if (!gp->value) return fail(EFAULT);
    struct user_gpu_intel_status s;
    if (gpu(USER_GPU_STATUS, address(&s))) return -1;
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

/* The place of a query item's answer, zeroed, or NULL if the item only asks
 * for its length or is refused; sets the item's length. */
static void *query_answer(struct drm_i915_query_item *item, size_t length) {
    bool asks = !item->length;
    bool ok = !item->flags && (asks || (item->length >= (int32_t)length && item->data_ptr));
    item->length = ok ? (int32_t)length : -EINVAL;
    return ok && !asks ? memset((void *)(uintptr_t)item->data_ptr, 0, length) : NULL;
}

static void i915_query_topology(struct drm_i915_query_item *item,
                                const struct user_gpu_intel_status *s) {
    uint32_t slice_bytes = (s->max_slices + 7u) / 8u;
    uint32_t ss_stride = (s->max_subslices + 7u) / 8u;
    uint32_t eu_stride = (s->max_eus_per_subslice + 7u) / 8u;
    uint32_t ss_bytes = s->max_slices * ss_stride;
    uint32_t eu_bytes = s->max_slices * s->max_subslices * eu_stride;
    struct drm_i915_query_topology_info *info =
        query_answer(item, sizeof(*info) + slice_bytes + ss_bytes + eu_bytes);
    if (!info) return;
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
}

static int i915_query(struct drm_i915_query *q) {
    if (q->flags || (q->num_items && !q->items_ptr)) return fail(EINVAL);
    struct user_gpu_intel_status s;
    if (gpu(USER_GPU_STATUS, address(&s))) return -1;
    struct drm_i915_query_item *items = (void *)(uintptr_t)q->items_ptr;
    for (uint32_t i = 0; i < q->num_items; ++i) {
        struct drm_i915_query_item *item = &items[i];
        switch (item->query_id) {
            case DRM_I915_QUERY_TOPOLOGY_INFO: i915_query_topology(item, &s); break;
            case DRM_I915_QUERY_ENGINE_INFO: {
                struct drm_i915_query_engine_info *info =
                    query_answer(item, sizeof(*info) + sizeof(info->engines[0]));
                if (!info) break;
                info->num_engines = 1;
                info->engines[0].engine.engine_class = I915_ENGINE_CLASS_RENDER;
                break;
            }
            case DRM_I915_QUERY_MEMORY_REGIONS: {
                struct drm_i915_query_memory_regions *info =
                    query_answer(item, sizeof(*info) + sizeof(info->regions[0]));
                if (!info) break;
                info->num_regions = 1;
                info->regions[0].region.memory_class = I915_MEMORY_CLASS_SYSTEM;
                info->regions[0].probed_size = USER_GPU_INTEL_PAGE_MAX;
                info->regions[0].unallocated_size = UINT64_MAX;
                break;
            }
            default: item->length = -EINVAL; break;
        }
    }
    return 0;
}

static int i915_gem_create(struct file *file, uint64_t size, uint32_t *handle) {
    if (!size || size > USER_GPU_INTEL_BUFFER_MAX) return fail(EINVAL);
    return new_object(file, size, handle);
}

static int i915_mmap_offset(struct object *o, void *argument) {
    struct drm_i915_gem_mmap_offset *m = argument;
    m->offset = (uint64_t)(o - objects) * PAGE;
    return 0;
}

static int i915_get_tiling(struct object *o, void *argument) {
    struct drm_i915_gem_get_tiling *t = argument;
    t->tiling_mode = o->tiling_mode;
    t->swizzle_mode = I915_BIT_6_SWIZZLE_NONE;
    t->phys_swizzle_mode = I915_BIT_6_SWIZZLE_NONE;
    return 0;
}

static int i915_set_tiling(struct object *o, void *argument) {
    struct drm_i915_gem_set_tiling *t = argument;
    o->tiling_mode = t->tiling_mode;
    o->stride = t->stride;
    t->swizzle_mode = I915_BIT_6_SWIZZLE_NONE;
    return 0;
}

static int i915_gem_wait(struct object *o, void *argument) {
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
    int r = intel_wait(0, kernel, abs_ns);
    pthread_mutex_lock(&lock);
    return r;
}

static int i915_gem_busy(struct object *o, void *argument) {
    struct drm_i915_gem_busy *b = argument;
    uint32_t kernel = o->kernel;
    pthread_mutex_unlock(&lock);
    int r = wait_until(0, kernel, 0);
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
    if (!eb->buffer_count || eb->buffer_count > USER_GPU_HANDLE_MAX || !eb->buffers_ptr)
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
            .gpu_address = objs[i].offset,
        };
        if (i == batch_idx) batch_cap = pages(o->size);
    }
    for (uint32_t i = 0; !err && i < fence_count; ++i) {
        const struct syncobj *s = find_syncobj(file, fences[i].handle);
        if (!s) {
            err = ENOENT;
            break;
        }
        if ((fences[i].flags & I915_EXEC_FENCE_WAIT) && !s->signaled && !s->fence) {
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
    int result = submit(&sub);
    free(kobjs);
    if (result < 0) return fail(-result);

    if (fence_count) {
        pthread_mutex_lock(&lock);
        for (uint32_t i = 0; i < fence_count; ++i) {
            if (!(fences[i].flags & I915_EXEC_FENCE_SIGNAL)) continue;
            struct syncobj *s = find_syncobj(file, fences[i].handle);
            if (!s) continue;
            s->signaled = false;
            s->fence = sub.fence;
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
            if (gpu(USER_GPU_STATUS, address(&s))) return -1;
            a->aper_size = s.gtt_size;
            a->aper_available_size = s.gtt_size;
            return 0;
        }
        case DRM_I915_GEM_CREATE: {
            struct drm_i915_gem_create *c = argument;
            return i915_gem_create(file, c->size, &c->handle);
        }
        case DRM_I915_GEM_CREATE_EXT: {
            struct drm_i915_gem_create_ext *c = argument;
            return i915_gem_create(file, c->size, &c->handle);
        }
        case DRM_I915_GEM_MMAP_GTT: /* same command slot as DRM_IOCTL_I915_GEM_MMAP_OFFSET */
            if (request != DRM_IOCTL_I915_GEM_MMAP_OFFSET &&
                request != DRM_IOCTL_I915_GEM_MMAP_GTT)
                return fail(EINVAL);
            return object_call(file, i915_mmap_offset, argument);
        case DRM_I915_GEM_SET_TILING: return object_call(file, i915_set_tiling, argument);
        case DRM_I915_GEM_GET_TILING: return object_call(file, i915_get_tiling, argument);
        case DRM_I915_GEM_SET_DOMAIN:
        case DRM_I915_GEM_SET_CACHING: return 0;
        case DRM_I915_GEM_GET_CACHING:
            ((struct drm_i915_gem_caching *)argument)->caching = I915_CACHING_CACHED;
            return 0;
        case DRM_I915_GEM_MADVISE: return object_call(file, gem_madvise, argument);
        case DRM_I915_GEM_WAIT: return object_call(file, i915_gem_wait, argument);
        case DRM_I915_GEM_BUSY: return object_call(file, i915_gem_busy, argument);
        case DRM_I915_GEM_USERPTR: return fail(ENODEV);
        case DRM_I915_GEM_CONTEXT_CREATE: {
            if (request != DRM_IOCTL_I915_GEM_CONTEXT_CREATE) return fail(EINVAL);
            struct drm_i915_gem_context_create *c = argument;
            int id = gpu(USER_GPU_INTEL_CONTEXT_NEW, 0);
            if (id < 0) return -1;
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
            return gpu(USER_GPU_INTEL_CONTEXT_DEL, d->ctx_id);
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
            if (gpu(USER_GPU_STATUS, address(&s))) return -1;
            rs->reset_count = s.faults;
            rs->batch_active = s.page_faults;
            rs->batch_pending = 0;
            return 0;
        }
        case DRM_I915_REG_READ: {
            struct drm_i915_reg_read *rr = argument;
            if ((rr->offset & ~1ull) == 0x2358ull) {
                struct user_gpu_intel_status s;
                if (gpu(USER_GPU_STATUS, address(&s))) return -1;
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

static void *device_mmap(void *state, size_t length, int, int, off_t offset) {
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

static int device_munmap(void *where, size_t) {
    int mine = 0;
    uint32_t kernel = 0;
    bool close_now = false;
    pthread_mutex_lock(&lock);
    for (unsigned i = 1; i <= high && !mine; ++i) {
        if (objects[i].mapping == where && objects[i].maps) {
            mine = 1;
            if (!--objects[i].maps && objects[i].closed) {
                kernel = objects[i].kernel;
                close_now = true;
                release_handle(i);
            }
        }
    }
    pthread_mutex_unlock(&lock);
    if (close_now) (void)sos2_gpu(USER_GPU_CLOSE, kernel);
    return mine;
}

static void *device_open(int) {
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
    for (uint32_t i = 1; i < syncobj_count; ++i)
        if (syncobjs[i].owner == file) release_syncobj(i);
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
        if (close_now) (void)sos2_gpu(USER_GPU_CLOSE, kernel);
    }
    free(state);
}

static const struct sos2_device render_node = {RENDER_NODE,  device_open, device_release,
                                               device_ioctl, device_mmap, device_munmap};

__attribute__((constructor)) static void register_render_node(void) {
    (void)sos2_device_register(&render_node);
}

/* No buffer descriptors. */
int drmPrimeHandleToFD(int, uint32_t, uint32_t, int *) { return fail(ENOSYS); }
int drmPrimeFDToHandle(int, int, uint32_t *) { return fail(ENOSYS); }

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

static drmDevicePtr new_device(void) {
    struct block {
        drmDevice device;
        char *nodes[DRM_NODE_MAX];
        char node[sizeof(RENDER_NODE)];
        union {
            drmPlatformBusInfo platform;
            drmPciBusInfo pci;
        } bus;
        union {
            drmPlatformDeviceInfo platform;
            drmPciDeviceInfo pci;
        } info;
        char *compatible[2], name[32];
    } *b = calloc(1, sizeof(*b));
    if (!b) return NULL;
    strcpy(b->node, RENDER_NODE);
    b->nodes[DRM_NODE_RENDER] = b->node;
    b->device.nodes = b->nodes;
    b->device.available_nodes = 1 << DRM_NODE_RENDER;
    if (is_intel()) {
        struct user_gpu_intel_status s;
        if (sos2_gpu(USER_GPU_STATUS, address(&s)) < 0) {
            free(b);
            return NULL;
        }
        b->bus.pci.dev = 2;
        b->info.pci = (drmPciDeviceInfo){
            .vendor_id = (uint16_t)s.vendor_id,
            .device_id = (uint16_t)s.device_id,
            .subvendor_id = (uint16_t)s.vendor_id,
            .subdevice_id = (uint16_t)s.device_id,
            .revision_id = (uint8_t)s.revision,
        };
        b->device.bustype = DRM_BUS_PCI;
        b->device.businfo.pci = &b->bus.pci;
        b->device.deviceinfo.pci = &b->info.pci;
    } else {
        struct user_gpu_adreno_status s = {0};
        (void)sos2_gpu(USER_GPU_STATUS, address(&s));
        snprintf(b->name, sizeof(b->name), "qcom,adreno-%x%x%x.%x", s.chip_id >> 24 & 15,
                 s.chip_id >> 16 & 15, s.chip_id >> 8 & 15, s.chip_id & 15);
        b->compatible[0] = b->name;
        strcpy(b->bus.platform.fullname, "adreno");
        b->info.platform.compatible = b->compatible;
        b->device.bustype = DRM_BUS_PLATFORM;
        b->device.businfo.platform = &b->bus.platform;
        b->device.deviceinfo.platform = &b->info.platform;
    }
    return &b->device;
}

int drmGetDevices2(uint32_t, drmDevicePtr devices[], int max) {
    if (!is_adreno() && !is_intel()) return 0;
    if (!devices || max < 1) return 1;
    devices[0] = new_device();
    return devices[0] ? 1 : -ENOMEM;
}

int drmGetDevice2(int fd, uint32_t, drmDevicePtr *device) {
    if (!device) return -EINVAL;
    if (!is_render_node(fd)) return -ENODEV;
    *device = new_device();
    return *device ? 0 : -ENOMEM;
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

char *drmGetRenderDeviceNameFromFd(int fd) {
    return is_render_node(fd) ? strdup(RENDER_NODE) : NULL;
}

char *drmGetPrimaryDeviceNameFromFd(int) { return NULL; }

int drmSyncobjDestroy(int fd, uint32_t handle) {
    struct drm_syncobj_destroy arg = {.handle = handle};
    return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &arg) ? -errno : 0;
}

int drmSyncobjFDToHandle(int, int, uint32_t *) { return fail(ENOSYS); }
int drmSyncobjImportSyncFile(int, uint32_t, int) { return fail(ENOSYS); }
int drmSyncobjExportSyncFile(int, uint32_t, int *) { return fail(ENOSYS); }

int drmSyncobjReset(int fd, const uint32_t *handles, uint32_t count) {
    struct drm_syncobj_array arg = {.handles = (uintptr_t)handles, .count_handles = count};
    return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_RESET, &arg) ? -errno : 0;
}
