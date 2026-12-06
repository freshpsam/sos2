/* libdrm for SOS2: the libdrm functions Mesa uses, and a render node,
 * /dev/dri/renderD128, served in user space over SYS_GPU: virtio-gpu for
 * QEMU's virgl, msm for the phones' Adrenos, the Nexus 5's 330 and the Redmi
 * 2's 306 (USER_GPU_INFO says which).
 *
 * Mesa's virgl winsys speaks the Linux virtio-gpu DRM interface. Here a buffer
 * object is a SYS_GPU resource plus a shadow copy in page memory, allocated on
 * first mapping; mmap returns the shadow, and the transfer ioctls copy boxes
 * between it and the resource. The device never sees the shadow, so the
 * capabilities under which the host reads guest memory while executing
 * commands (inline and copy transfers) are hidden and Mesa always uses the
 * transfer ioctls. Formats, sample counts and binds are narrowed to what
 * SYS_GPU accepts. SYS_GPU operations complete before they return, so waits
 * never block, and there are no fence descriptors (the DRM version is 0.0).
 *
 * Mesa's freedreno speaks Linux's msm interface, version 1.5: softpin, with
 * the kernel choosing each buffer's GPU address, and robustness. A buffer
 * object is a kernel buffer, mapped where the GPU sees it, which mmap
 * returns; commands go to the kernel as they are, which copies and checks
 * them (include/adreno_check.h). Fences count the page's jobs, so every
 * queue shares one sequence; there are no fence descriptors or syncobjs.
 *
 * A description's buffer objects are released when it closes, and buffer
 * descriptors (PRIME) keep theirs alive; shadows still mapped stay valid
 * until munmap, like Linux mappings outliving the object. */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sos2/device.h>
#include <sos2/services.h>
#include <time.h>
#include <xf86drm.h>
#include <virtgpu_drm.h>
#include <msm_drm.h>
#include "virgl_hw.h"
#include "drm_status.h"

#define RENDER_NODE "/dev/dri/renderD128"
/* Handles for either device: freedreno keeps more buffers than virgl has
 * resources (a page drawing a busy canvas held 1140 at once). */
#define OBJECTS \
    (USER_GPU_A3XX_BUFFERS > USER_GPU_RESOURCES ? USER_GPU_A3XX_BUFFERS : USER_GPU_RESOURCES)
#define PAGE        4096u

/* queues: msm submit queues made. */
struct file {
    uint32_t queues;
};

/* A SYS_GPU resource and its shadow, or an Adreno buffer (resource its
 * kernel handle, shadow where it is mapped). Handles and exported
 * descriptors hold references; the last to go destroys the resource. */
struct buffer {
    uint32_t resource, size, references;
    void *shadow;
    unsigned maps;
    /* Every buffer not yet destroyed, a handle's or only a descriptor's:
     * munmap finds a mapped shadow here. link is what points at this one. */
    struct buffer *next, **link;
};

struct object {
    struct file *owner;
    struct buffer *buffer;
};
/* Indexed by buffer object handle; 0 is never a handle. Every handle below
 * hint is in use, and none above high. */
static struct object objects[OBJECTS + 1];
static unsigned hint = 1, high;
static struct buffer *live;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

/* Set once GPU painting must stop (web_gpu.cpp reads it). On virgl any
 * failed request does, as it disables the host context every file shares.
 * On the Adreno a refused request (a refused job, the page's GPU budget)
 * touches that request alone: only the page painting's own file's failures
 * count, or the GPU's (USER_ENODEV). Its file is the process's first: the
 * painting display opens the node before any WebGL context does. */
static int failed;
static const struct file *painting;

static int fail(int error) {
    errno = error;
    return -1;
}

static int fail_sos2(int result) {
    errno = sos2_errno(result);
    return -1;
}

static bool adreno(void);

/* A failed request of file's (NULL: no one file's). */
static void note_failure(const struct file *file, int result) {
    if (!adreno() || result == USER_ENODEV || !file ||
        file == __atomic_load_n(&painting, __ATOMIC_ACQUIRE))
        __atomic_store_n(&failed, 1, __ATOMIC_RELEASE);
}

/* Every SYS_GPU request after setup goes through here, so a failure is seen. */
static int request(const struct file *file, unsigned op, uintptr_t argument, uint32_t size) {
    int result = sos2_gpu(op, argument, size);
    if (result < 0) note_failure(file, result);
    return result;
}

int sos2_drm_failed(void) { return __atomic_load_n(&failed, __ATOMIC_ACQUIRE); }

static uint32_t pages(uint32_t size) { return (size + PAGE - 1) & ~(PAGE - 1); }

static uintptr_t address(const void *p) { return (uintptr_t)p; }

/* Caller holds lock: file's object for a handle, but not one whose buffer is
 * still being made (reserve). */
static struct object *find(struct file *file, uint32_t handle) {
    return handle && handle <= OBJECTS && objects[handle].owner == file && objects[handle].buffer
               ? &objects[handle]
               : NULL;
}

/* Caller holds lock: a handle of file's for b, or 0 when none is left. */
static unsigned take_handle(struct file *file, struct buffer *b) {
    unsigned handle = hint;
    while (handle <= OBJECTS && objects[handle].owner) ++handle;
    if (handle > OBJECTS) return 0;
    objects[handle] = (struct object){file, b};
    hint = handle + 1;
    if (handle > high) high = handle;
    return handle;
}

/* Caller holds lock. */
static void release_handle(unsigned handle) {
    objects[handle] = (struct object){0};
    if (handle < hint) hint = handle;
    while (high && !objects[high].owner) --high;
}

/* USER_GPU_VIRGL or USER_GPU_ADRENO, or not above 0 without a GPU: what the
 * kernel offered when first asked. A process keeps the path it took: a GPU
 * that fails its test later is gone from INFO, and its requests fail. */
static int gpu_kind(void) {
    static int kind = INT32_MIN;
    int known = __atomic_load_n(&kind, __ATOMIC_RELAXED);
    if (known == INT32_MIN) {
        known = sos2_gpu(USER_GPU_INFO, 0, 0);
        __atomic_store_n(&kind, known, __ATOMIC_RELAXED);
    }
    return known;
}

static bool adreno(void) { return gpu_kind() == USER_GPU_ADRENO; }

/* A buffer and a handle for it, taken before the request that makes its
 * object, which runs unlocked; 0 (errno set) when either is missing. */
static unsigned reserve(struct file *file, struct buffer **b) {
    *b = calloc(1, sizeof(**b));
    unsigned handle = 0;
    if (*b) {
        pthread_mutex_lock(&lock);
        handle = take_handle(file, NULL);
        pthread_mutex_unlock(&lock);
        if (!handle) free(*b);
    }
    if (!handle) errno = ENOMEM;
    return handle;
}

/* The reserved handle gets its buffer, made by a request that returned
 * result, or is given back when that failed. */
static int publish(unsigned handle, struct buffer *b, int result) {
    pthread_mutex_lock(&lock);
    if (result < 0) release_handle(handle);
    else {
        objects[handle].buffer = b;
        b->next = live;
        if (live) live->link = &b->next;
        b->link = &live;
        live = b;
    }
    pthread_mutex_unlock(&lock);
    if (result >= 0) return 0;
    free(b);
    return fail_sos2(result);
}

static bool ensure_shadow(struct buffer *b) {
    if (b->shadow) return true;
    void *p =
        mmap(NULL, pages(b->size), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return false;
    b->shadow = p;
    return true;
}

/* Caller holds lock; a buffer it returns has no references left and must be
 * destroyed once the lock is released. */
static struct buffer *unreference(struct buffer *b) {
    if (--b->references) return NULL;
    *b->link = b->next;
    if (b->next) b->next->link = b->link;
    return b;
}

static int destroy(struct buffer *b, bool counted) {
    /* The kernel unmaps an Adreno buffer, still mapped or not; a virgl
     * resource's shadow still mapped stays until munmap, like a Linux
     * mapping. */
    unsigned op = adreno() ? USER_GPU_A3XX_CLOSE : USER_GPU_DESTROY;
    int result = counted ? request(NULL, op, b->resource, 0) : sos2_gpu(op, b->resource, 0);
    if (!adreno() && b->shadow && !b->maps) munmap(b->shadow, pages(b->size));
    free(b);
    return result;
}

static int getparam(struct drm_virtgpu_getparam *p) {
    int value;
    switch (p->param) {
        case VIRTGPU_PARAM_3D_FEATURES:
        case VIRTGPU_PARAM_CAPSET_QUERY_FIX: value = 1; break;
        case VIRTGPU_PARAM_RESOURCE_BLOB:
        case VIRTGPU_PARAM_HOST_VISIBLE:
        case VIRTGPU_PARAM_CROSS_DEVICE:
        case VIRTGPU_PARAM_CONTEXT_INIT: value = 0; break;
        default: return fail(EINVAL);
    }
    /* Like Linux, the result is an int. */
    memcpy((void *)(uintptr_t)p->value, &value, sizeof(value));
    return 0;
}

static void narrow_formats(struct virgl_supported_format_mask *mask) {
    uint32_t allowed[16] = {0};
#define FORMAT(id, bytes) allowed[(id) / 32] |= 1u << ((id) % 32);
    USER_GPU_FORMATS(FORMAT)
#undef FORMAT
    for (unsigned i = 0; i < 16; ++i) mask->bitmask[i] &= allowed[i];
}

#define HAS(bytes, type, field) ((bytes) >= offsetof(type, field) + sizeof(((type *)0)->field))

static int get_caps(struct drm_virtgpu_get_caps *c) {
    union virgl_caps *caps = (union virgl_caps *)(uintptr_t)c->addr;
    struct user_gpu_caps query = {c->cap_set_id, address(caps), c->size};
    int bytes = sos2_gpu(USER_GPU_CAPS, address(&query), sizeof(query));
    if (bytes < 0) return fail(bytes == USER_ENODEV ? EINVAL : sos2_errno(bytes));
    unsigned n = (unsigned)bytes;
    if (HAS(n, struct virgl_caps_v1, depthstencil)) {
        narrow_formats(&caps->v1.sampler);
        narrow_formats(&caps->v1.render);
        narrow_formats(&caps->v1.depthstencil);
    }
    if (HAS(n, struct virgl_caps_v1, max_samples)) caps->v1.max_samples = 0;
    if (c->cap_set_id != 2) return 0;
    if (HAS(n, struct virgl_caps_v2, capability_bits))
        caps->v2.capability_bits &= ~(VIRGL_CAP_TRANSFER | VIRGL_CAP_COPY_TRANSFER);
    if (HAS(n, struct virgl_caps_v2, capability_bits_v2))
        caps->v2.capability_bits_v2 &= ~VIRGL_CAP_V2_COPY_TRANSFER_BOTH_DIRECTIONS;
    if (HAS(n, struct virgl_caps_v2, supported_multisample_formats))
        memset(&caps->v2.supported_multisample_formats, 0,
               sizeof(caps->v2.supported_multisample_formats));
    return 0;
}

static int resource_create(struct file *file, struct drm_virtgpu_resource_create *c) {
    uint32_t bind = c->bind;
    /* Guest-memory-only buffers (fences, query results) become staging
     * buffers, which the host also keeps in guest memory. Sharing and
     * display hints do not apply to a page's private resources. */
    if (bind & VIRGL_BIND_CUSTOM) bind = (bind & ~VIRGL_BIND_CUSTOM) | VIRGL_BIND_STAGING;
    bind &= ~(VIRGL_BIND_DISPLAY_TARGET | VIRGL_BIND_SCANOUT | VIRGL_BIND_SHARED |
              VIRGL_BIND_CURSOR | VIRGL_BIND_PREFER_EMULATED_BGRA | VIRGL_BIND_SHARED_SUBFLAGS);
    struct buffer *b;
    unsigned handle = reserve(file, &b);
    if (!handle) return -1;
    /* Mesa leaves depth and array size 0 for some buffers; like Linux, a zero
     * size means one page. */
    uint32_t size = c->size ? c->size : PAGE;
    struct user_gpu_resource r = {0,
                                  c->target,
                                  c->format,
                                  bind,
                                  c->width,
                                  c->height,
                                  c->depth ? c->depth : 1,
                                  c->array_size ? c->array_size : 1,
                                  c->last_level,
                                  c->nr_samples,
                                  c->flags,
                                  size};
    int id = request(NULL, USER_GPU_CREATE, address(&r), sizeof(r));
    if (id >= 0) *b = (struct buffer){.resource = (uint32_t)id, .size = size, .references = 1};
    if (publish(handle, b, id)) return -1;
    c->bo_handle = handle;
    c->res_handle = (uint32_t)id;
    return 0;
}

static int object_call(struct file *file, uint32_t handle,
                       int (*call)(struct buffer *, uint32_t, void *), void *argument) {
    pthread_mutex_lock(&lock);
    struct object *o = find(file, handle);
    int result = o ? call(o->buffer, handle, argument) : fail(ENOENT);
    pthread_mutex_unlock(&lock);
    return result;
}

static int resource_info(struct buffer *b, uint32_t handle, void *argument) {
    (void)handle;
    struct drm_virtgpu_resource_info *i = argument;
    i->res_handle = b->resource;
    i->size = b->size;
    i->blob_mem = 0;
    return 0;
}

static int map(struct buffer *b, uint32_t handle, void *argument) {
    (void)b;
    struct drm_virtgpu_map *m = argument;
    m->offset = (uint64_t)handle * PAGE;
    return 0;
}

static int transfer(struct buffer *b, void *argument, bool upload) {
    struct drm_virtgpu_3d_transfer_to_host *t = argument;
    if (!ensure_shadow(b)) return fail(ENOMEM);
    if (t->offset >= b->size) return fail(EINVAL);
    struct user_gpu_transfer u = {
        b->resource, t->level,  t->box.x,        t->box.y,
        t->box.z,    t->box.w,  t->box.h,        t->box.d,
        t->offset,   t->stride, t->layer_stride, address((char *)b->shadow + t->offset)};
    int result =
        request(NULL, upload ? USER_GPU_UPLOAD : USER_GPU_DOWNLOAD, address(&u), sizeof(u));
    return result < 0 ? fail_sos2(result) : 0;
}

static int upload(struct buffer *b, uint32_t handle, void *argument) {
    (void)handle;
    return transfer(b, argument, true);
}

static int download(struct buffer *b, uint32_t handle, void *argument) {
    (void)handle;
    return transfer(b, argument, false);
}

static int wait_idle(struct buffer *b, uint32_t handle, void *argument) {
    (void)b;
    (void)handle;
    (void)argument;
    return 0;
}

static int execbuffer(struct drm_virtgpu_execbuffer *e) {
    if (e->flags || e->num_in_syncobjs || e->num_out_syncobjs) return fail(EINVAL);
    if (!e->size) return 0;
    struct user_gpu_submit s = {(user_ptr)e->command, e->size};
    int result = request(NULL, USER_GPU_SUBMIT, address(&s), sizeof(s));
    return result < 0 ? fail_sos2(result) : 0;
}

static int gem_close(struct file *file, struct drm_gem_close *c) {
    pthread_mutex_lock(&lock);
    struct object *o = find(file, c->handle);
    struct buffer *gone = o ? unreference(o->buffer) : NULL;
    if (o) release_handle(c->handle);
    pthread_mutex_unlock(&lock);
    if (!o) return fail(EINVAL);
    int result = gone ? destroy(gone, true) : 0;
    return result < 0 ? fail_sos2(result) : 0;
}

static int version(struct drm_version *v) {
    bool msm = adreno();
    const char *name = msm ? "msm" : "virtio_gpu", *date = "0",
               *desc = msm ? "Adreno 3xx over SOS2 SYS_GPU" : "virtio-gpu over SOS2 SYS_GPU";
    v->version_major = msm ? 1 : 0;
    v->version_minor = msm ? 5 : 0;
    v->version_patchlevel = 0;
    const char *text[3] = {name, date, desc};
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
        case DRM_CAP_PRIME: c->value = DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT; return 0;
        case DRM_CAP_SYNCOBJ:
        case DRM_CAP_SYNCOBJ_TIMELINE: c->value = 0; return 0;
        default: return fail(EINVAL);
    }
}

/* ---- msm ---- */

static int adreno_status(const struct file *file, struct user_a3xx_status *s) {
    int result = request(file, USER_GPU_A3XX_STATUS, address(s), sizeof(*s));
    return result < 0 ? fail_sos2(result) : 0;
}

/* Linux's msm takes absolute CLOCK_MONOTONIC times, as Mesa makes them. */
static uint32_t microseconds_left(const struct drm_msm_timespec *t) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    int64_t left =
        ((int64_t)t->tv_sec - now.tv_sec) * 1000000 + ((int64_t)t->tv_nsec - now.tv_nsec) / 1000;
    return left <= 0 ? 0 : left >= UINT32_MAX ? UINT32_MAX - 1 : (uint32_t)left;
}

/* A fence (handle 0) or a buffer's last job; a timeout is no failure. */
static int adreno_wait(uint32_t fence, uint32_t handle, uint32_t us) {
    struct user_a3xx_wait w = {fence, handle, us};
    int result = sos2_gpu(USER_GPU_A3XX_WAIT, address(&w), sizeof(w));
    return result < 0 ? fail_sos2(result) : 0;
}

static int get_param(const struct file *file, struct drm_msm_param *p) {
    struct user_a3xx_status s;
    if (p->pipe != MSM_PIPE_3D0) return fail(EINVAL);
    if (adreno_status(file, &s)) return -1;
    switch (p->param) {
        case MSM_PARAM_GPU_ID: p->value = s.gpu_id; return 0;
        case MSM_PARAM_CHIP_ID: p->value = s.chip_id; return 0;
        case MSM_PARAM_MAX_FREQ: p->value = s.max_frequency; return 0;
        /* Tile memory, which freedreno sizes its tiles from and the kernel
         * wipes before another page's jobs. The base is Linux's for every
         * Adreno before the A650. */
        case MSM_PARAM_GMEM_SIZE: p->value = s.gmem_size; return 0;
        case MSM_PARAM_GMEM_BASE: p->value = 0x100000; return 0;
        case MSM_PARAM_PRIORITIES: p->value = 1; return 0;
        /* This page's faults, as Linux counts its own address space's: the
         * kernel replays other pages' jobs after a reset, so Mesa must not
         * take their faults for a reset that cost this page anything. */
        case MSM_PARAM_FAULTS: p->value = s.page_faults; return 0;
        default: return fail(EINVAL);
    }
}

static int gem_new(struct file *file, struct drm_msm_gem_new *n) {
    if (!n->size || n->size > USER_GPU_A3XX_BUFFER_MAX || (n->flags & MSM_BO_CACHED_COHERENT) ||
        (n->flags & ~(MSM_BO_SCANOUT | MSM_BO_GPU_READONLY | MSM_BO_NO_SHARE | MSM_BO_CACHE_MASK)))
        return fail(EINVAL);
    struct buffer *b;
    unsigned handle = reserve(file, &b);
    if (!handle) return -1;
    struct user_a3xx_buffer k = {(uint32_t)n->size, 0, 0};
    int result = request(file, USER_GPU_A3XX_NEW, address(&k), sizeof(k));
    if (!result)
        *b = (struct buffer){.resource = k.handle, .size = (uint32_t)n->size, .references = 1,
                             .shadow = (void *)(uintptr_t)k.address};
    if (publish(handle, b, result)) return -1;
    n->handle = handle;
    return 0;
}

static int gem_info(struct buffer *b, uint32_t handle, void *argument) {
    struct drm_msm_gem_info *i = argument;
    switch (i->info) {
        case MSM_INFO_GET_OFFSET: i->value = (uint64_t)handle * PAGE; return 0;
        case MSM_INFO_GET_IOVA: i->value = (uintptr_t)b->shadow; return 0;
        case MSM_INFO_GET_FLAGS: i->value = 0; return 0;
        case MSM_INFO_SET_NAME: return 0;
        case MSM_INFO_GET_NAME: i->len = 0; return 0;
        default: return fail(EINVAL);
    }
}

static int cpu_prep(struct buffer *b, uint32_t handle, void *argument) {
    (void)handle;
    const struct drm_msm_gem_cpu_prep *p = argument;
    if (p->op & ~(uint32_t)MSM_PREP_FLAGS) return fail(EINVAL);
    bool poll = (p->op & MSM_PREP_NOSYNC) != 0;
    uint32_t resource = b->resource, us = poll ? 0 : microseconds_left(&p->timeout);
    /* Waits release the lock object_call holds. */
    pthread_mutex_unlock(&lock);
    int result = adreno_wait(0, resource, us);
    if (result && poll && errno == ETIMEDOUT) errno = EBUSY;
    pthread_mutex_lock(&lock);
    return result;
}

static int madvise_buffer(struct buffer *b, uint32_t handle, void *argument) {
    (void)b;
    (void)handle;
    /* Buffers are never purged. */
    ((struct drm_msm_gem_madvise *)argument)->retained = 1;
    return 0;
}

static void store_barrier(void) {
    /* The page's writes to its write-combined buffers reach memory before
     * the GPU may read them, as the CPU that runs the submit is another. */
#if defined(__arm__) || defined(__aarch64__)
    __asm__ volatile("dsb sy" ::: "memory");
#else
    __sync_synchronize();
#endif
}

/* One job of count commands, waiting for the page's oldest job while its
 * queue is full: 0 with the job's fence, or the kernel's error. */
static int submit_job(const struct drm_msm_gem_submit_cmd *cmds, uint32_t count,
                      const uint32_t *handles, uint32_t buffers, uint32_t *fence) {
    struct user_a3xx_command commands[USER_GPU_A3XX_COMMANDS];
    for (uint32_t i = 0; i < count; ++i)
        commands[i] = (struct user_a3xx_command){handles[cmds[i].submit_idx], cmds[i].submit_offset,
                                                 cmds[i].size};
    struct user_a3xx_submit k = {address(commands), address(handles), count, buffers, 0};
    store_barrier();
    int result;
    while ((result = sos2_gpu(USER_GPU_A3XX_SUBMIT, address(&k), sizeof(k))) == USER_EAGAIN) {
        struct user_a3xx_status status;
        int asked = sos2_gpu(USER_GPU_A3XX_STATUS, address(&status), sizeof(status));
        if (asked < 0) return asked;
        (void)adreno_wait(status.retired + 1, 0, 1000000);
    }
    *fence = k.fence;
    return result;
}

static int gem_submit(struct file *file, struct drm_msm_gem_submit *s) {
    const uint32_t allowed = MSM_PIPE_ID_MASK | MSM_SUBMIT_NO_IMPLICIT | MSM_SUBMIT_FENCE_FD_IN;
    if ((s->flags & MSM_PIPE_ID_MASK) != MSM_PIPE_3D0 || (s->flags & ~allowed) ||
        s->nr_in_syncobjs || s->nr_out_syncobjs || !s->nr_cmds ||
        s->nr_bos > USER_GPU_A3XX_BUFFERS || (s->queueid && s->queueid > file->queues))
        return fail(EINVAL);
    const struct drm_msm_gem_submit_bo *bos = (const void *)(uintptr_t)s->bos;
    const struct drm_msm_gem_submit_cmd *cmds = (const void *)(uintptr_t)s->cmds;
    uint32_t handles[USER_GPU_A3XX_BUFFERS];
    bool known = true;
    pthread_mutex_lock(&lock);
    for (uint32_t i = 0; i < s->nr_bos && known; ++i) {
        struct object *o = find(file, bos[i].handle);
        if (o) handles[i] = o->buffer->resource;
        else known = false;
    }
    pthread_mutex_unlock(&lock);
    if (!known) return fail(EINVAL);
    for (uint32_t i = 0; i < s->nr_cmds; ++i) {
        const struct drm_msm_gem_submit_cmd *c = &cmds[i];
        if (c->type != MSM_SUBMIT_CMD_BUF || c->nr_relocs || c->submit_idx >= s->nr_bos)
            return fail(EINVAL);
    }
    /* msm 1.5 sets no command limit, and Mesa merges the submits it deferred
     * into one of any length: it goes as jobs of USER_GPU_A3XX_COMMANDS
     * commands at most, in order, each listing every buffer. A job too big
     * for the kernel's checked copies goes again as two halves, and so do the
     * rest of the submit's. The last job's fence stands for them all. */
    uint32_t fence = 0, chunk = USER_GPU_A3XX_COMMANDS;
    for (uint32_t done = 0; done < s->nr_cmds;) {
        uint32_t count = s->nr_cmds - done < chunk ? s->nr_cmds - done : chunk;
        int result = submit_job(cmds + done, count, handles, s->nr_bos, &fence);
        if (result == USER_EFBIG && count > 1) {
            chunk = (count + 1) / 2;
            continue;
        }
        if (result < 0) {
            note_failure(file, result);
            return fail_sos2(result);
        }
        done += count;
    }
    s->fence = fence;
    s->fence_fd = -1;
    return 0;
}

/* The argument size each msm command takes (Mesa's msm_drm.h), so that no
 * other layout is read past its end. */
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
        case DRM_COMMAND_BASE + DRM_MSM_GET_PARAM: return get_param(file, argument);
        case DRM_COMMAND_BASE + DRM_MSM_SET_PARAM: {
            const struct drm_msm_param *p = argument;
            return p->param == MSM_PARAM_COMM || p->param == MSM_PARAM_CMDLINE ? 0 : fail(EINVAL);
        }
        case DRM_COMMAND_BASE + DRM_MSM_GEM_NEW: return gem_new(file, argument);
        case DRM_COMMAND_BASE + DRM_MSM_GEM_INFO:
            return object_call(file, ((struct drm_msm_gem_info *)argument)->handle, gem_info,
                               argument);
        case DRM_COMMAND_BASE + DRM_MSM_GEM_CPU_PREP:
            return object_call(file, ((struct drm_msm_gem_cpu_prep *)argument)->handle, cpu_prep,
                               argument);
        case DRM_COMMAND_BASE + DRM_MSM_GEM_CPU_FINI: return 0;
        case DRM_COMMAND_BASE + DRM_MSM_GEM_SUBMIT: return gem_submit(file, argument);
        case DRM_COMMAND_BASE + DRM_MSM_WAIT_FENCE: {
            const struct drm_msm_wait_fence *w = argument;
            if (w->queueid > file->queues) return fail(EINVAL);
            return w->fence ? adreno_wait(w->fence, 0, microseconds_left(&w->timeout)) : 0;
        }
        case DRM_COMMAND_BASE + DRM_MSM_GEM_MADVISE:
            return object_call(file, ((struct drm_msm_gem_madvise *)argument)->handle,
                               madvise_buffer, argument);
        case DRM_COMMAND_BASE + DRM_MSM_SUBMITQUEUE_NEW: {
            struct drm_msm_submitqueue *q = argument;
            if (q->flags & ~(uint32_t)MSM_SUBMITQUEUE_ALLOW_PREEMPT || q->prio) return fail(EINVAL);
            pthread_mutex_lock(&lock);
            q->id = ++file->queues;
            pthread_mutex_unlock(&lock);
            return 0;
        }
        case DRM_COMMAND_BASE + DRM_MSM_SUBMITQUEUE_CLOSE: return 0;
        case DRM_COMMAND_BASE + DRM_MSM_SUBMITQUEUE_QUERY: {
            struct drm_msm_submitqueue_query *q = argument;
            struct user_a3xx_status status;
            if (q->param != MSM_SUBMITQUEUE_PARAM_FAULTS || q->id > file->queues)
                return fail(EINVAL);
            if (!q->data) {
                q->len = sizeof(uint64_t);
                return 0;
            }
            if (q->len < sizeof(uint64_t)) return fail(EINVAL);
            if (adreno_status(file, &status)) return -1;
            uint64_t faults = status.page_faults;
            memcpy((void *)(uintptr_t)q->data, &faults, sizeof(faults));
            return 0;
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
    if (adreno()) return msm_ioctl(file, request, argument);
    switch (request) {
        case DRM_IOCTL_VIRTGPU_GETPARAM: return getparam(argument);
        case DRM_IOCTL_VIRTGPU_GET_CAPS: return get_caps(argument);
        case DRM_IOCTL_VIRTGPU_RESOURCE_CREATE: return resource_create(file, argument);
        case DRM_IOCTL_VIRTGPU_RESOURCE_INFO:
            return object_call(file, ((struct drm_virtgpu_resource_info *)argument)->bo_handle,
                               resource_info, argument);
        case DRM_IOCTL_VIRTGPU_MAP:
            return object_call(file, ((struct drm_virtgpu_map *)argument)->handle, map, argument);
        case DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST:
            return object_call(file,
                               ((struct drm_virtgpu_3d_transfer_to_host *)argument)->bo_handle,
                               upload, argument);
        case DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST:
            return object_call(file,
                               ((struct drm_virtgpu_3d_transfer_from_host *)argument)->bo_handle,
                               download, argument);
        case DRM_IOCTL_VIRTGPU_WAIT:
            return object_call(file, ((struct drm_virtgpu_3d_wait *)argument)->handle, wait_idle,
                               argument);
        case DRM_IOCTL_VIRTGPU_EXECBUFFER: return execbuffer(argument);
        default: return fail(EINVAL);
    }
}

static void *device_mmap(void *state, size_t length, int prot, int flags, off_t offset) {
    (void)prot;
    (void)flags;
    if (offset < 0 || (offset & (PAGE - 1))) {
        errno = EINVAL;
        return MAP_FAILED;
    }
    pthread_mutex_lock(&lock);
    struct object *o = find(state, (uint32_t)offset / PAGE);
    void *result = MAP_FAILED;
    struct buffer *b = o ? o->buffer : NULL;
    if (!b || !length || length > pages(b->size)) errno = EINVAL;
    else if (!adreno() && !ensure_shadow(b)) errno = ENOMEM;
    else {
        ++b->maps;
        result = b->shadow;
    }
    pthread_mutex_unlock(&lock);
    return result;
}

static int device_munmap(void *state, void *where, size_t length) {
    (void)state;
    (void)length;
    int mine = 0;
    pthread_mutex_lock(&lock);
    /* A buffer only a descriptor keeps is still the buffer's mapping. */
    for (struct buffer *b = live; b && !mine; b = b->next)
        if (b->shadow == where && b->maps) {
            --b->maps;
            mine = 1;
        }
    pthread_mutex_unlock(&lock);
    return mine;
}

static void *device_open(int flags) {
    (void)flags;
    if (gpu_kind() != USER_GPU_VIRGL && !adreno()) {
        errno = ENODEV;
        return NULL;
    }
    struct file *file = calloc(1, sizeof(*file));
    if (!file) errno = ENOMEM;
    else {
        const struct file *none = NULL;
        (void)__atomic_compare_exchange_n(&painting, &none, file, false, __ATOMIC_ACQ_REL,
                                          __ATOMIC_ACQUIRE);
    }
    return file;
}

static void device_release(void *state) {
    pthread_mutex_lock(&lock);
    unsigned last = high;
    pthread_mutex_unlock(&lock);
    for (unsigned i = 1; i <= last; ++i) {
        pthread_mutex_lock(&lock);
        struct buffer *gone = NULL;
        if (objects[i].owner == state) {
            if (objects[i].buffer) gone = unreference(objects[i].buffer);
            release_handle(i);
        }
        pthread_mutex_unlock(&lock);
        if (gone) (void)destroy(gone, false);
    }
    const struct file *self = state;
    (void)__atomic_compare_exchange_n(&painting, &self, NULL, false, __ATOMIC_ACQ_REL,
                                      __ATOMIC_ACQUIRE);
    free(state);
}

static const struct sos2_device render_node = {RENDER_NODE,  device_open, device_release,
                                               device_ioctl, device_mmap, device_munmap};

__attribute__((constructor)) static void register_render_node(void) {
    (void)sos2_device_register(&render_node);
}

/* PRIME: a buffer descriptor holds a reference to its buffer, so the buffer
 * outlives the handle it came from. Every file of the process shares one
 * SYS_GPU context, so any of them may import it. */
struct export {
    struct buffer *buffer;
};

static void export_release(void *state) {
    struct export *e = state;
    pthread_mutex_lock(&lock);
    struct buffer *gone = unreference(e->buffer);
    pthread_mutex_unlock(&lock);
    if (gone) (void)destroy(gone, false);
    free(e);
}
static const struct sos2_device buffer_descriptor = {"dma-buf", NULL, export_release,
                                                     NULL,      NULL, NULL};

int drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime) {
    struct file *file = sos2_device_state(fd, &render_node);
    if (!file) return -1;
    struct export *e = malloc(sizeof(*e));
    if (!e) return fail(ENOMEM);
    pthread_mutex_lock(&lock);
    struct object *o = find(file, handle);
    if (o) {
        e->buffer = o->buffer;
        ++e->buffer->references;
    }
    pthread_mutex_unlock(&lock);
    if (!o) {
        free(e);
        return fail(ENOENT);
    }
    int out = sos2_device_open_state(&buffer_descriptor, e, (flags & DRM_CLOEXEC) ? O_CLOEXEC : 0);
    if (out < 0) {
        int error = errno;
        export_release(e);
        errno = error;
        return -1;
    }
    *prime = out;
    return 0;
}

int drmPrimeFDToHandle(int fd, int prime, uint32_t *handle) {
    struct file *file = sos2_device_state(fd, &render_node);
    struct export *e = file ? sos2_device_state(prime, &buffer_descriptor) : NULL;
    if (!e) return -1;
    pthread_mutex_lock(&lock);
    /* Like Linux, a file has one handle per buffer. */
    unsigned found = 0;
    for (unsigned i = 1; i <= high && !found; ++i)
        if (objects[i].owner == file && objects[i].buffer == e->buffer) found = i;
    if (!found && (found = take_handle(file, e->buffer))) ++e->buffer->references;
    pthread_mutex_unlock(&lock);
    if (!found) return fail(ENOMEM);
    *handle = found;
    return 0;
}

int sos2_drm_buffer_resource(int prime) {
    struct export *e = sos2_device_state(prime, &buffer_descriptor);
    return e && !adreno() ? (int)e->buffer->resource : -1;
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

/* freedreno's msm backend sends some commands write-only. */
int drmCommandWrite(int fd, unsigned long index, void *data, unsigned long size) {
    unsigned long request = DRM_IOC(DRM_IOC_WRITE, DRM_IOCTL_BASE, DRM_COMMAND_BASE + index, size);
    return drmIoctl(fd, request, data) ? -errno : 0;
}

int drmCloseBufferHandle(int fd, uint32_t handle) {
    struct drm_gem_close c = {handle, 0};
    return drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &c);
}

/* Linux's device-tree name for the Adreno: qcom,adreno-, its chip's core,
 * major and minor revisions, then its patch level. */
static void adreno_compatible(char out[18]) {
    struct user_a3xx_status s = {0};
    (void)sos2_gpu(USER_GPU_A3XX_STATUS, address(&s), sizeof(s));
    memcpy(out, "qcom,adreno-", 12);
    for (unsigned i = 0; i < 4; ++i)
        out[12 + i + (i == 3)] = (char)('0' + (s.chip_id >> (24 - 8 * i) & 15));
    out[15] = '.';
    out[17] = 0;
}

/* One platform device with only a render node. Like libdrm, each device is
 * one allocation that drmFreeDevice releases. */
static drmDevicePtr new_device(void) {
    char chip[18];
    if (adreno()) adreno_compatible(chip);
    const char *name = adreno() ? "adreno" : "virtio-gpu",
               *compatible = adreno() ? chip : "virtio,gpu";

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

int drmGetDevices2(uint32_t flags, drmDevicePtr devices[], int max) {
    (void)flags;
    if (gpu_kind() <= 0) return 0;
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
    return a && b && a->bustype == b->bustype && a->bustype == DRM_BUS_PLATFORM &&
           !strcmp(a->businfo.platform->fullname, b->businfo.platform->fullname);
}

char *drmGetDeviceNameFromFd2(int fd) { return is_render_node(fd) ? strdup(RENDER_NODE) : NULL; }

char *drmGetRenderDeviceNameFromFd(int fd) { return drmGetDeviceNameFromFd2(fd); }

char *drmGetPrimaryDeviceNameFromFd(int fd) {
    (void)fd;
    return NULL;
}

int drmGetNodeTypeFromFd(int fd) { return is_render_node(fd) ? DRM_NODE_RENDER : -1; }

/* No sync objects: every operation completes before it returns. */
int drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle) {
    (void)fd;
    (void)flags;
    (void)handle;
    return fail(ENOSYS);
}

int drmSyncobjDestroy(int fd, uint32_t handle) {
    (void)fd;
    (void)handle;
    return fail(ENOSYS);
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
    (void)fd;
    (void)handles;
    (void)count;
    (void)timeout;
    (void)flags;
    (void)first;
    return fail(ENOSYS);
}

int drmSyncobjReset(int fd, const uint32_t *handles, uint32_t count) {
    (void)fd;
    (void)handles;
    (void)count;
    return fail(ENOSYS);
}

int drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t count) {
    (void)fd;
    (void)handles;
    (void)count;
    return fail(ENOSYS);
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
