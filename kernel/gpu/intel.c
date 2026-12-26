#include "client.h"
#include "intel.h"
#include "process/kernel_io.h"
#include "memory/page_alloc.h"
#include "platform.h"
#include "memory/vm.h"

/* SYS_GPU on an x64 PC with an Intel Gen9 integrated GPU (kernel/gpu/intel.h):
 * serves pages through Mesa's iris (sdk/drm/drm.c's i915 PCI render node).
 * Runs on CPU 0: requests on the service worker, waits in the syscall path
 * (syscall.c), and hardware polling on each turn of the kernel's loop.
 *
 * Isolation. Each page gets its own 48-bit PPGTT (backed by a shared read-only
 * scratch hierarchy for unmapped regions) and its own RCS0 Logical Ring
 * Context(s). Buffers are zeroed kernel pages mapped cache-coherently into the
 * process (vm_map_device_pages) and softpinned into the page's PPGTT at
 * user-chosen 48-bit addresses. Closed buffers are unmapped from the PPGTT
 * once earlier jobs pass, unmapped from the process with epoch tracking, and
 * their physical pages are freed only once both the GPU fence has passed and
 * every online CPU has dropped stale translations (vm_tlb_quiescent).
 *
 * An engine that will not reset ends the GPU's use for the boot (broken), as
 * a wedged GPU's in Linux: a submission fails with USER_EIO, which Mesa takes
 * for a lost context, and everything else goes on. */

enum {
    CLIENTS = 16,
    QUEUE = 8,
    TOTAL_BYTES = 512u << 20, /* 512 MiB across all pages */
    RESERVE_PAGES = 16384,    /* keep 64 MiB of RAM free */
    TIMEOUT_US = 2000000,     /* 2 s per batch before engine reset */
    IDLE_US = 250000,         /* release forcewake after 250 ms idle */
};

struct buffer {
    bool used, closed;
    unsigned pages;
    uintptr_t *phys_pages;
    user_ptr cpu_address; /* 0 once unmapped, at unmap_epoch */
    uint64_t gpu_address;
    uint32_t last_fence;
    uint64_t unmap_epoch;
};

struct ctx_slot {
    struct intel_hw_ctx *hw; /* NULL: free */
    bool closing, banned;
    uint32_t last_fence;
};

struct job {
    uint32_t fence;
    struct ctx_slot *ctx;
    uint64_t batch_gpu_va;
};

struct gpu_client {
    bool used;
    struct vm_space *space;
    struct intel_ppgtt *ppgtt;
    struct buffer *buffers; /* USER_GPU_HANDLE_MAX entries */
    unsigned closed;        /* of them, those not yet freed */
    uint32_t bytes;
    uint32_t submitted, retired;
    uint32_t faults;
    struct ctx_slot contexts[USER_GPU_INTEL_CONTEXT_MAX + 1]; /* 0 = default */
    struct job queue[QUEUE];
    unsigned head, count;
};

enum { BUFFER_TABLE_PAGES = PAGES(USER_GPU_HANDLE_MAX * sizeof(struct buffer)) };

static struct gpu_client clients[CLIENTS];
static uint32_t total_bytes;
static uint32_t total_faults;
static bool hw_initialized, broken;

/* Currently executing job on RCS0 (one at a time). */
static struct gpu_client *active_client;
static uint32_t active_seqno; /* never 0 */
static uint64_t active_started_us;
static uint64_t idle_since_us;
static bool awake;
static unsigned turn;

static struct user_gpu_intel_object submit_objects[USER_GPU_HANDLE_MAX];

static bool passed(const struct gpu_client *c, uint32_t fence) {
    return !fence || (int32_t)(c->retired - fence) >= 0;
}

static struct buffer *find_buffer(const struct gpu_client *c, uint64_t handle) {
    if (!handle || handle > USER_GPU_HANDLE_MAX) return 0;
    struct buffer *b = &c->buffers[handle - 1];
    return b->used && !b->closed ? b : 0;
}

/* The pages of a buffer's list of its pages. */
static unsigned list_pages(unsigned pages) {
    return PAGES(pages * sizeof(uintptr_t));
}

static void unpin(struct gpu_client *c, struct buffer *b) {
    if (b->gpu_address) intel_ppgtt_unmap(c->ppgtt, b->gpu_address, b->pages);
    b->gpu_address = 0;
}

static void free_buffer(struct gpu_client *c, struct buffer *b) {
    unpin(c, b);
    for (unsigned i = 0; i < b->pages; ++i)
        intel_ppgtt_free_page(c->ppgtt, (void *)b->phys_pages[i]);
    pages_free(b->phys_pages, list_pages(b->pages));
    c->bytes -= b->pages * PAGE_SIZE;
    total_bytes -= b->pages * PAGE_SIZE;
    if (b->closed) --c->closed;
    *b = (struct buffer){0};
}

/* The closed buffers and contexts whose jobs have run go, a buffer's pages
 * once no CPU has a stale translation of them. */
static void reap(struct gpu_client *c) {
    for (unsigned i = 0; c->closed && i < USER_GPU_HANDLE_MAX; ++i) {
        struct buffer *b = &c->buffers[i];
        if (!b->closed || !passed(c, b->last_fence)) continue;
        unpin(c, b);
        if (b->cpu_address) {
            b->unmap_epoch = vm_unmap_device_pages(c->space, b->cpu_address, b->pages);
            b->cpu_address = 0;
        }
        if (vm_tlb_quiescent(b->unmap_epoch)) free_buffer(c, b);
    }
    for (unsigned i = 1; i <= USER_GPU_INTEL_CONTEXT_MAX; ++i) {
        struct ctx_slot *slot = &c->contexts[i];
        if (!slot->closing || !passed(c, slot->last_fence)) continue;
        intel_ctx_destroy(slot->hw);
        *slot = (struct ctx_slot){0};
    }
}

/* The hardware's number for a context: no other's, and not 0. */
static uint32_t make_hw_id(const struct gpu_client *c, unsigned ctx_slot) {
    return (uint32_t)(c - clients) * (USER_GPU_INTEL_CONTEXT_MAX + 1u) + ctx_slot + 1u;
}

static struct ctx_slot *ensure_context(struct gpu_client *c, uint32_t ctx_id) {
    if (ctx_id > USER_GPU_INTEL_CONTEXT_MAX) return 0;
    struct ctx_slot *slot = &c->contexts[ctx_id];
    if (!ctx_id && !slot->hw) slot->hw = intel_ctx_create(c->ppgtt, make_hw_id(c, 0));
    return slot->hw && !slot->closing ? slot : 0;
}

/* The oldest job leaves the queue: it has run, or never will. */
static void retire_head(struct gpu_client *c) {
    c->retired = c->queue[c->head].fence;
    c->head = (c->head + 1u) % QUEUE;
    --c->count;
}

static void retire_active_job(struct gpu_client *c, bool faulted) {
    struct ctx_slot *slot = c->queue[c->head].ctx;
    retire_head(c);
    if (faulted) {
        ++total_faults;
        ++c->faults;
        slot->banned = true;
        if (!broken) intel_ctx_reset_state(slot->hw);
        /* Retire any queued jobs targeting the banned context so waiters wake. */
        while (c->count && c->queue[c->head].ctx == slot) retire_head(c);
    }
    active_client = 0;
    idle_since_us = time_us();
    for (unsigned i = 0; broken && i < CLIENTS; ++i) {
        clients[i].count = 0;
        clients[i].retired = clients[i].submitted;
        reap(&clients[i]);
    }
}

static void dispatch_next(void) {
    if (active_client || broken) return;
    for (unsigned i = 0; i < CLIENTS; ++i) {
        unsigned idx = (turn + i) % CLIENTS;
        struct gpu_client *c = &clients[idx];
        if (!c->count) continue;
        turn = (idx + 1u) % CLIENTS;

        const struct job *j = &c->queue[c->head];
        if (j->ctx->banned) {
            retire_head(c);
            reap(c);
            continue;
        }
        if (!++active_seqno) ++active_seqno;
        if (!intel_gpu_submit(j->ctx->hw, j->batch_gpu_va, active_seqno)) {
            broken = true;
            retire_active_job(c, true);
            return;
        }
        awake = true;
        active_client = c;
        active_started_us = time_us();
        return;
    }
}

void gpu_client_poll(void) {
    if (active_client) {
        struct intel_gpu_progress p;
        intel_gpu_progress(&p);
        bool done = p.seqno == active_seqno && p.idle;
        if (p.fault || (!done && time_us() - active_started_us >= TIMEOUT_US)) {
            broken = !intel_gpu_reset();
            retire_active_job(active_client, true);
        } else if (done) {
            retire_active_job(active_client, false);
        }
    }

    for (unsigned i = 0; i < CLIENTS; ++i) reap(&clients[i]);

    dispatch_next();

    if (!active_client && awake && time_us() - idle_since_us >= IDLE_US) {
        intel_gpu_idle();
        awake = false;
    }
}

static bool ensure_hw_ready(void) {
    if (broken || !intel_gpu_available()) return false;
    if (!hw_initialized) hw_initialized = intel_gpu_init_hw();
    broken = !hw_initialized;
    return hw_initialized;
}

static struct gpu_client *open_client(struct vm_space *space) {
    if (!ensure_hw_ready()) return 0;
    struct gpu_client *c = clients;
    while (c < clients + CLIENTS && c->used) ++c;
    if (c == clients + CLIENTS) return 0;
    struct intel_ppgtt *ppgtt = intel_ppgtt_create();
    struct buffer *buffers = ppgtt ? pages_alloc(BUFFER_TABLE_PAGES, 1) : 0;
    if (!buffers) {
        if (ppgtt) intel_ppgtt_destroy(ppgtt);
        return 0;
    }
    *c = (struct gpu_client){.used = true, .space = space, .ppgtt = ppgtt, .buffers = buffers};
    return c;
}

static int status_call(const struct gpu_client *c, const struct vm_space *space, user_ptr address) {
    if (!intel_gpu_available()) return USER_ENODEV;
    struct user_gpu_intel_status s;
    intel_gpu_info(&s);
    s.faults = total_faults;
    if (c) {
        s.page_faults = c->faults;
        s.retired = c->retired;
    }
    return vm_copy_to_user(space, address, &s, sizeof(s)) ? 0 : USER_EFAULT;
}

static int close_buffer(struct gpu_client *c, uint64_t handle) {
    struct buffer *b = find_buffer(c, handle);
    if (!b) return USER_EINVAL;
    b->closed = true;
    ++c->closed;
    reap(c);
    return 0;
}

static int new_buffer(struct gpu_client *c, struct vm_space *space, user_ptr address) {
    struct user_gpu_buffer req;
    if (!vm_copy_from_user(space, &req, address, sizeof(req))) return USER_EFAULT;
    if (!req.size || req.size > USER_GPU_INTEL_BUFFER_MAX) return USER_EINVAL;
    unsigned pages = PAGES(req.size);
    uint32_t bytes = pages * PAGE_SIZE;
    if (c->bytes + bytes > USER_GPU_INTEL_PAGE_MAX || total_bytes + bytes > TOTAL_BYTES ||
        pages_available() < pages + RESERVE_PAGES)
        return USER_ENOMEM;

    unsigned slot = 0, taken = 0;
    while (slot < USER_GPU_HANDLE_MAX && c->buffers[slot].used) ++slot;
    if (slot == USER_GPU_HANDLE_MAX) return USER_ENOMEM;

    uintptr_t *phys_pages = pages_alloc(list_pages(pages), 1);
    if (!phys_pages) return USER_ENOMEM;
    while (taken < pages && (phys_pages[taken] = (uintptr_t)pages_alloc(1, 1))) ++taken;
    req.address = taken == pages ? vm_map_device_pages(space, phys_pages, pages) : 0;
    if (!req.address) {
        for (unsigned i = 0; i < taken; ++i) pages_free((void *)phys_pages[i], 1);
        pages_free(phys_pages, list_pages(pages));
        return USER_ENOMEM;
    }

    c->buffers[slot] = (struct buffer){
        .used = true, .pages = pages, .phys_pages = phys_pages, .cpu_address = req.address};
    c->bytes += bytes;
    total_bytes += bytes;
    req.handle = slot + 1u;
    if (vm_copy_to_user(space, address, &req, sizeof(req))) return 0;
    close_buffer(c, req.handle);
    return USER_EFAULT;
}

static int context_new(struct gpu_client *c) {
    for (unsigned i = 1; i <= USER_GPU_INTEL_CONTEXT_MAX; ++i) {
        if (c->contexts[i].hw) continue;
        c->contexts[i].hw = intel_ctx_create(c->ppgtt, make_hw_id(c, i));
        return c->contexts[i].hw ? (int)i : USER_ENOMEM;
    }
    return USER_ENOMEM;
}

static int context_del(struct gpu_client *c, uint64_t ctx_id) {
    if (!ctx_id || ctx_id > USER_GPU_INTEL_CONTEXT_MAX || !c->contexts[ctx_id].hw ||
        c->contexts[ctx_id].closing)
        return USER_EINVAL;
    c->contexts[ctx_id].closing = true;
    reap(c);
    return 0;
}

static bool ranges_overlap(uint64_t a, uint64_t a_len, uint64_t b, uint64_t b_len) {
    return a < b + b_len && b < a + a_len;
}

/* Accept 48-bit PPGTT addresses in either Intel canonical form (bits [63:48]
 * sign-extended from bit 47, as Mesa iris supplies) or raw 48-bit form, and
 * return the 48-bit offset into the 4-level page table. */
static bool normalize_gpu_va(uint64_t raw, uint64_t len, uint64_t *out_48) {
    uint64_t top = raw >> 48;
    if (top != 0 && !(top == 0xffffu && (raw & (1ull << 47)))) return false;
    uint64_t va = raw & ((1ull << 48) - 1ull);
    if (!va || (va & (PAGE_SIZE - 1u)) || len > (1ull << 48) - va) return false;
    if (va < (1ull << 47) && va + len > (1ull << 47)) return false;
    *out_48 = va;
    return true;
}

/* Puts a buffer at gpu_address. Mesa chooses the addresses, and gives an idle
 * buffer's to another without a call: what lies there leaves, once the jobs
 * that use it have run. */
static int pin(struct gpu_client *c, struct buffer *b, uint64_t gpu_address) {
    if (b->gpu_address == gpu_address) return 0;
    if (!passed(c, b->last_fence)) return USER_EAGAIN;
    uint64_t length = (uint64_t)b->pages * PAGE_SIZE;
    for (unsigned i = 0; i < USER_GPU_HANDLE_MAX; ++i) {
        struct buffer *other = &c->buffers[i];
        if (other == b || !other->gpu_address ||
            !ranges_overlap(gpu_address, length, other->gpu_address,
                            (uint64_t)other->pages * PAGE_SIZE))
            continue;
        if (!passed(c, other->last_fence)) return USER_EAGAIN;
        unpin(c, other);
    }
    unpin(c, b);
    if (!intel_ppgtt_map(c->ppgtt, gpu_address, b->phys_pages, b->pages, true)) return USER_ENOMEM;
    b->gpu_address = gpu_address;
    return 0;
}

static int submit_call(struct gpu_client *c, const struct vm_space *space, user_ptr address) {
    struct user_gpu_intel_submit s;
    if (!vm_copy_from_user(space, &s, address, sizeof(s))) return USER_EFAULT;
    if (!s.object_count || s.object_count > USER_GPU_HANDLE_MAX || !s.batch_len ||
        (s.batch_offset & 3u) || (s.batch_len & 3u))
        return USER_EINVAL;
    if (c->count == QUEUE) return USER_EAGAIN;

    struct ctx_slot *slot = ensure_context(c, s.ctx_id);
    if (!slot) return USER_EINVAL;
    if (slot->banned) return USER_EIO;

    if (!vm_copy_from_user(space, submit_objects, s.objects,
                           (size_t)s.object_count * sizeof(submit_objects[0])))
        return USER_EFAULT;

    /* Validate all referenced BOs and GPU VAs, and locate the batch. */
    struct buffer *batch_buf = 0;
    for (unsigned i = 0; i < s.object_count; ++i) {
        struct user_gpu_intel_object *o = &submit_objects[i];
        struct buffer *b = find_buffer(c, o->handle);
        if (!b || !normalize_gpu_va(o->gpu_address, (uint64_t)b->pages * PAGE_SIZE,
                                    &o->gpu_address))
            return USER_EINVAL;
        if (o->handle == s.batch_handle) batch_buf = b;
    }
    if (!batch_buf) return USER_EINVAL;
    uint64_t batch_cap = (uint64_t)batch_buf->pages * PAGE_SIZE;
    if ((uint64_t)s.batch_offset > batch_cap || (uint64_t)s.batch_len > batch_cap - s.batch_offset)
        return USER_EINVAL;

    /* Softpin any newly placed or moved BOs into the client's 48-bit PPGTT.
     * Of two that overlap, the second took the first's place. */
    for (unsigned i = 0; i < s.object_count; ++i) {
        const struct user_gpu_intel_object *o = &submit_objects[i];
        int error = pin(c, &c->buffers[o->handle - 1u], o->gpu_address);
        if (error) return error;
    }
    for (unsigned i = 0; i < s.object_count; ++i)
        if (c->buffers[submit_objects[i].handle - 1u].gpu_address != submit_objects[i].gpu_address)
            return USER_EINVAL;

    uint32_t fence = ++c->submitted;
    if (!fence) fence = ++c->submitted;
    slot->last_fence = fence;
    for (unsigned i = 0; i < s.object_count; ++i)
        c->buffers[submit_objects[i].handle - 1u].last_fence = fence;

    unsigned tail = (c->head + c->count) % QUEUE;
    c->queue[tail] = (struct job){
        .fence = fence,
        .ctx = slot,
        .batch_gpu_va = batch_buf->gpu_address + s.batch_offset,
    };
    ++c->count;

    s.fence = fence;
    if (!vm_copy_to_user(space, address, &s, sizeof(s))) {
        /* Still keep the job queued (fence is valid); caller gets EFAULT. */
        dispatch_next();
        return USER_EFAULT;
    }
    dispatch_next();
    return 0;
}

int gpu_client_call(struct gpu_client **state, struct vm_space *space, uint32_t op,
                    user_ptr address) {
    if (op == USER_GPU_INFO) return intel_gpu_available() && !broken ? USER_GPU_INTEL : 0;
    struct gpu_client *c = *state;
    if (op == USER_GPU_STATUS) return status_call(c, space, address);
    if (op < USER_GPU_NEW || op > USER_GPU_INTEL_CONTEXT_DEL || op == USER_GPU_WAIT)
        return USER_EINVAL;
    if (broken && (op == USER_GPU_SUBMIT || op == USER_GPU_INTEL_CONTEXT_NEW))
        return USER_EIO;
    if (!c && (op == USER_GPU_CLOSE || op == USER_GPU_INTEL_CONTEXT_DEL)) return USER_EBADF;
    if (!c) {
        c = open_client(space);
        if (!c) return broken || !intel_gpu_available() ? USER_ENODEV : USER_ENOMEM;
        *state = c;
    }
    switch (op) {
        case USER_GPU_NEW: return new_buffer(c, space, address);
        case USER_GPU_CLOSE: return close_buffer(c, address);
        case USER_GPU_SUBMIT: return submit_call(c, space, address);
        case USER_GPU_INTEL_CONTEXT_NEW: return context_new(c);
        case USER_GPU_INTEL_CONTEXT_DEL: return context_del(c, address);
        default: return USER_EINVAL;
    }
}

int gpu_client_wait(const struct gpu_client *c, const struct vm_space *space, user_ptr address,
                    uint32_t *fence, uint64_t *deadline) {
    struct user_gpu_wait w;
    if (!vm_copy_from_user(space, &w, address, sizeof(w))) return USER_EFAULT;
    if (!intel_gpu_available()) return USER_ENODEV;
    if (!c) return w.fence ? USER_EINVAL : USER_EBADF;
    uint32_t target = w.fence;
    if (!target) {
        const struct buffer *b = find_buffer(c, w.handle);
        if (!b) return USER_EINVAL;
        target = b->last_fence;
    } else if ((int32_t)(c->submitted - target) < 0) {
        return USER_EINVAL;
    }
    if (passed(c, target)) return 0;
    if (!w.timeout_us) return USER_ETIMEDOUT;
    *fence = target;
    *deadline = time_us() + w.timeout_us;
    return 1;
}

bool gpu_client_passed(const struct gpu_client *c, uint32_t fence) {
    return !c || passed(c, fence);
}

void gpu_client_close(struct gpu_client **state) {
    struct gpu_client *c = *state;
    *state = 0;
    if (!c) return;
    /* Jobs not on the GPU never start; the one on it runs out, or the poll
     * resets the GPU. The service worker yields meanwhile. */
    c->count = active_client == c;
    while (active_client == c) kernel_io_wait();
    /* The process's threads have left their CPUs, which so dropped its
     * translations (process.c). */
    for (unsigned i = 0; i < USER_GPU_HANDLE_MAX; ++i)
        if (c->buffers[i].used) free_buffer(c, &c->buffers[i]);
    for (unsigned i = 0; i <= USER_GPU_INTEL_CONTEXT_MAX; ++i)
        intel_ctx_destroy(c->contexts[i].hw);
    intel_ppgtt_destroy(c->ppgtt);
    pages_free(c->buffers, BUFFER_TABLE_PAGES);
    *c = (struct gpu_client){0};
}

unsigned gpu_client_kept_pages(void) { return intel_gpu_kept_pages(); }
