#include "gpu_client.h"
#ifdef SOS2_GPU_INTEL
#include "intel_gpu.h"
#include "page_alloc.h"
#include "platform.h"
#include "process.h"
#include "vm.h"
#include <string.h>

/* SYS_GPU on an x64 PC with an Intel Gen9 integrated GPU (include/intel_gpu.h):
 * serves pages through Mesa's iris (sdk/drm/drm.c's i915 PCI render node).
 * Runs on CPU 0: requests on the service worker, waits in the syscall path
 * (process.c), and hardware polling on each turn of the kernel's loop.
 *
 * Isolation. Each page gets its own 48-bit PPGTT (backed by a shared read-only
 * scratch hierarchy for unmapped regions) and its own RCS0 Logical Ring
 * Context(s). Buffers are zeroed kernel pages mapped cache-coherently into the
 * process (vm_map_device_pages) and softpinned into the page's PPGTT at
 * user-chosen 48-bit addresses validated against overlaps. Closed buffers are
 * unmapped from the PPGTT once earlier jobs pass, unmapped from the process
 * with epoch tracking, and their physical pages are freed only once both the
 * GPU fence has passed and every online CPU has dropped stale translations
 * (vm_tlb_quiescent). */

enum {
    CLIENTS = 16,
    QUEUE = 8,
    TOTAL_BYTES = 512u << 20, /* 512 MiB across all pages */
    RESERVE_PAGES = 16384,    /* keep 64 MiB of RAM free */
    TIMEOUT_US = 2000000,     /* 2 s per batch before engine reset */
    IDLE_US = 250000,         /* release forcewake after 250 ms idle */
};

struct buffer {
    bool used, closed, unmapped;
    unsigned pages;
    unsigned phys_list_pages;
    uintptr_t *phys_pages;
    user_ptr cpu_address;
    uint64_t gpu_address;
    uint32_t last_fence;
    uint64_t unmap_epoch;
};

struct ctx_slot {
    bool used, closing, banned;
    struct intel_hw_ctx *hw;
};

struct job {
    uint32_t fence;
    uint32_t ctx_slot;
    uint64_t batch_gpu_va;
};

struct gpu_client {
    bool used, closing;
    uint32_t id;
    struct vm_space *space;
    struct intel_ppgtt *ppgtt;
    struct buffer *buffers; /* USER_GPU_INTEL_HANDLE_MAX entries */
    uint32_t bytes;
    uint32_t submitted, retired;
    uint32_t faults;
    struct ctx_slot contexts[USER_GPU_INTEL_CONTEXT_MAX + 1]; /* 0 = default */
    struct job queue[QUEUE];
    unsigned head, count;
};

enum {
    BUFFER_TABLE_PAGES =
        (USER_GPU_INTEL_HANDLE_MAX * sizeof(struct buffer) + PAGE_SIZE - 1) / PAGE_SIZE,
};

static struct gpu_client clients[CLIENTS];
static uint32_t next_client_id = 1;
static uint32_t total_bytes;
static uint32_t total_faults;
static bool hw_initialized, broken;

/* Currently executing job on RCS0 (one at a time). */
static struct gpu_client *active_client;
static uint32_t active_seqno;
static uint32_t next_seqno = 1;
static uint64_t active_started_us;
static uint64_t idle_since_us;
static bool awake;
static unsigned turn;

static struct user_gpu_intel_object submit_objects[USER_GPU_INTEL_OBJECT_MAX];
static uint32_t submit_handles[USER_GPU_INTEL_OBJECT_MAX];

static bool passed(const struct gpu_client *c, uint32_t fence) {
    return !fence || (int32_t)(c->retired - fence) >= 0;
}

static struct buffer *find_buffer(struct gpu_client *c, uint32_t handle) {
    if (!c || !c->buffers || !handle || handle > USER_GPU_INTEL_HANDLE_MAX) return 0;
    struct buffer *b = &c->buffers[handle - 1];
    return b->used && !b->closed ? b : 0;
}

static void free_buffer_storage(struct gpu_client *c, struct buffer *b) {
    if (b->gpu_address && c->ppgtt) {
        intel_ppgtt_unmap(c->ppgtt, b->gpu_address, b->pages);
        b->gpu_address = 0;
    }
    if (b->phys_pages) {
        for (unsigned i = 0; i < b->pages; ++i)
            if (b->phys_pages[i]) pages_free((void *)b->phys_pages[i], 1);
        pages_free(b->phys_pages, b->phys_list_pages);
        b->phys_pages = 0;
    }
    uint32_t bytes = b->pages * PAGE_SIZE;
    c->bytes -= bytes;
    total_bytes -= bytes;
    *b = (struct buffer){0};
}

static void reap_closed_buffers(struct gpu_client *c) {
    if (!c->buffers) return;
    for (unsigned i = 0; i < USER_GPU_INTEL_HANDLE_MAX; ++i) {
        struct buffer *b = &c->buffers[i];
        if (!b->used || !b->closed) continue;
        if (!passed(c, b->last_fence)) continue;
        if (b->gpu_address && c->ppgtt) {
            intel_ppgtt_unmap(c->ppgtt, b->gpu_address, b->pages);
            b->gpu_address = 0;
        }
        if (!b->unmapped) {
            b->unmapped = true;
            if (!c->closing && c->space && b->cpu_address) {
                b->unmap_epoch = vm_unmap_device_pages(c->space, b->cpu_address, b->pages);
                process_room_freed(c->space, b->cpu_address);
            } else {
                b->unmap_epoch = 0;
            }
            b->cpu_address = 0;
        }
        if (b->unmap_epoch && !vm_tlb_quiescent(b->unmap_epoch)) continue;
        free_buffer_storage(c, b);
    }
}

static bool client_has_closed_buffers(const struct gpu_client *c) {
    if (!c->buffers) return false;
    for (unsigned i = 0; i < USER_GPU_INTEL_HANDLE_MAX; ++i)
        if (c->buffers[i].used) return true;
    return false;
}

static bool ctx_in_flight(const struct gpu_client *c, unsigned ctx_id) {
    for (unsigned i = 0; i < c->count; ++i)
        if (c->queue[(c->head + i) % QUEUE].ctx_slot == ctx_id) return true;
    return false;
}

static void reap_closed_contexts(struct gpu_client *c) {
    for (unsigned i = 1; i <= USER_GPU_INTEL_CONTEXT_MAX; ++i) {
        if (!c->contexts[i].used || !c->contexts[i].closing) continue;
        if (ctx_in_flight(c, i)) continue;
        if (c->contexts[i].hw) intel_ctx_destroy(c->contexts[i].hw);
        c->contexts[i] = (struct ctx_slot){0};
    }
}

static void finish_closing_client(struct gpu_client *c) {
    if (!c->closing || active_client == c || c->count) return;
    reap_closed_buffers(c);
    if (client_has_closed_buffers(c)) return;
    for (unsigned i = 0; i <= USER_GPU_INTEL_CONTEXT_MAX; ++i) {
        if (c->contexts[i].hw) {
            intel_ctx_destroy(c->contexts[i].hw);
            c->contexts[i] = (struct ctx_slot){0};
        }
    }
    if (c->ppgtt) {
        intel_ppgtt_destroy(c->ppgtt);
        c->ppgtt = 0;
    }
    if (c->buffers) {
        pages_free(c->buffers, BUFFER_TABLE_PAGES);
        c->buffers = 0;
    }
    *c = (struct gpu_client){0};
}

static uint32_t make_hw_id(const struct gpu_client *c, unsigned ctx_slot) {
    /* Unique 8-bit non-zero hardware context ID per (client slot, ctx slot). */
    unsigned client_index = (unsigned)(c - clients);
    uint32_t id = (client_index * (USER_GPU_INTEL_CONTEXT_MAX + 1u) + ctx_slot + 1u) & 0xfffu;
    return id ? id : 1u;
}

static struct ctx_slot *ensure_context(struct gpu_client *c, uint32_t ctx_id) {
    if (ctx_id > USER_GPU_INTEL_CONTEXT_MAX) return 0;
    struct ctx_slot *slot = &c->contexts[ctx_id];
    if (ctx_id == 0 && !slot->used) {
        slot->hw = intel_ctx_create(c->ppgtt, make_hw_id(c, 0));
        if (!slot->hw) return 0;
        slot->used = true;
    }
    return slot->used && !slot->closing ? slot : 0;
}

static void fail_all_queued(void) {
    active_client = 0;
    for (unsigned i = 0; i < CLIENTS; ++i) {
        struct gpu_client *c = &clients[i];
        if (!c->used) continue;
        c->count = 0;
        c->retired = c->submitted;
        reap_closed_buffers(c);
        reap_closed_contexts(c);
        if (c->closing) finish_closing_client(c);
    }
}

static void retire_active_job(struct gpu_client *c, bool faulted) {
    struct job *j = &c->queue[c->head];
    uint32_t fault_ctx = j->ctx_slot;
    c->head = (c->head + 1u) % QUEUE;
    --c->count;
    c->retired = j->fence;
    if (faulted) {
        ++total_faults;
        ++c->faults;
        if (fault_ctx <= USER_GPU_INTEL_CONTEXT_MAX) {
            c->contexts[fault_ctx].banned = true;
            if (c->contexts[fault_ctx].hw) intel_ctx_reset_state(c->contexts[fault_ctx].hw);
        }
        /* Retire any queued jobs targeting the banned context so waiters wake. */
        while (c->count && c->queue[c->head].ctx_slot == fault_ctx) {
            c->retired = c->queue[c->head].fence;
            c->head = (c->head + 1u) % QUEUE;
            --c->count;
        }
    }
    if (c->closing && !c->count) c->retired = c->submitted;
    active_client = 0;
    idle_since_us = time_us();
    reap_closed_buffers(c);
    reap_closed_contexts(c);
    if (c->closing) finish_closing_client(c);
}

static void dispatch_next(void) {
    if (active_client || broken || !hw_initialized) return;
    for (unsigned i = 0; i < CLIENTS; ++i) {
        unsigned idx = (turn + i) % CLIENTS;
        struct gpu_client *c = &clients[idx];
        if (!c->used || !c->count) continue;
        turn = (idx + 1u) % CLIENTS;

        struct job *j = &c->queue[c->head];
        struct ctx_slot *slot =
            j->ctx_slot <= USER_GPU_INTEL_CONTEXT_MAX ? &c->contexts[j->ctx_slot] : 0;
        if (c->closing || !slot || !slot->used || !slot->hw || slot->banned) {
            c->head = (c->head + 1u) % QUEUE;
            --c->count;
            c->retired = (c->closing && !c->count) ? c->submitted : j->fence;
            reap_closed_buffers(c);
            reap_closed_contexts(c);
            if (c->closing) finish_closing_client(c);
            continue;
        }
        uint32_t seqno = next_seqno++;
        if (!seqno) seqno = next_seqno++;
        if (!intel_gpu_submit(slot->hw, j->batch_gpu_va, seqno)) {
            broken = true;
            retire_active_job(c, true);
            fail_all_queued();
            return;
        }
        awake = true;
        active_client = c;
        active_seqno = seqno;
        active_started_us = time_us();
        return;
    }
}

void gpu_client_poll(void) {
    if (active_client) {
        struct intel_gpu_progress p;
        intel_gpu_progress(&p);
        bool done = (p.seqno == active_seqno && p.idle);
        bool timed_out = !done && (time_us() - active_started_us >= TIMEOUT_US);
        if (p.fault || timed_out) {
            if (!intel_gpu_reset()) broken = true;
            retire_active_job(active_client, true);
            if (broken) fail_all_queued();
        } else if (done) {
            retire_active_job(active_client, false);
        }
    }

    for (unsigned i = 0; i < CLIENTS; ++i) {
        if (!clients[i].used) continue;
        reap_closed_buffers(&clients[i]);
        reap_closed_contexts(&clients[i]);
        if (clients[i].closing) finish_closing_client(&clients[i]);
    }

    dispatch_next();

    if (!active_client && awake && time_us() - idle_since_us >= IDLE_US) {
        intel_gpu_idle();
        awake = false;
    }
}

static bool ensure_hw_ready(void) {
    if (broken || !intel_gpu_available()) return false;
    if (hw_initialized) return true;
    if (!intel_gpu_init_hw()) {
        broken = true;
        return false;
    }
    hw_initialized = true;
    return true;
}

static struct gpu_client *open_client(struct vm_space *space) {
    if (!ensure_hw_ready()) return 0;
    struct gpu_client *c = 0;
    for (unsigned i = 0; i < CLIENTS; ++i)
        if (!clients[i].used) {
            c = &clients[i];
            break;
        }
    if (!c) return 0;
    struct intel_ppgtt *ppgtt = intel_ppgtt_create();
    struct buffer *buffers = ppgtt ? pages_alloc(BUFFER_TABLE_PAGES, 1) : 0;
    if (!ppgtt || !buffers) {
        if (ppgtt) intel_ppgtt_destroy(ppgtt);
        if (buffers) pages_free(buffers, BUFFER_TABLE_PAGES);
        return 0;
    }
    *c = (struct gpu_client){
        .used = true,
        .id = next_client_id++,
        .space = space,
        .ppgtt = ppgtt,
        .buffers = buffers,
    };
    return c;
}

static int status_call(const struct gpu_client *c, const struct vm_space *space, user_ptr address) {
    if (!intel_gpu_available() || broken) return USER_ENODEV;
    struct intel_gpu_info info;
    intel_gpu_info(&info);
    struct user_gpu_intel_status s = {
        .vendor_id = info.vendor_id,
        .device_id = info.device_id,
        .revision = info.revision,
        .timestamp_frequency = info.timestamp_frequency,
        .slice_mask = info.slice_mask,
        .subslice_mask = info.subslice_mask,
        .eu_total = info.eu_total,
        .max_slices = info.max_slices,
        .max_subslices = info.max_subslices,
        .max_eus_per_subslice = info.max_eus_per_subslice,
        .gtt_size = info.gtt_size,
        .faults = total_faults,
        .page_faults = c ? c->faults : 0,
        .retired = c ? c->retired : 0,
    };
    memcpy(s.subslice_masks, info.subslice_masks, sizeof(s.subslice_masks));
    memcpy(s.eu_masks, info.eu_masks, sizeof(s.eu_masks));
    return vm_copy_to_user(space, address, &s, sizeof(s)) ? 0 : USER_EFAULT;
}

static int new_buffer(struct gpu_client *c, struct vm_space *space, user_ptr address) {
    struct user_gpu_intel_buffer req;
    if (!vm_copy_from_user(space, &req, address, sizeof(req))) return USER_EFAULT;
    if (!req.size || req.size > USER_GPU_INTEL_BUFFER_MAX) return USER_EINVAL;
    unsigned pages = (req.size + PAGE_SIZE - 1u) / PAGE_SIZE;
    uint32_t bytes = pages * PAGE_SIZE;
    if (c->bytes + bytes > USER_GPU_INTEL_PAGE_MAX || total_bytes + bytes > TOTAL_BYTES ||
        pages_available() < pages + RESERVE_PAGES)
        return USER_ENOMEM;

    unsigned slot = USER_GPU_INTEL_HANDLE_MAX;
    for (unsigned i = 0; i < USER_GPU_INTEL_HANDLE_MAX; ++i)
        if (!c->buffers[i].used) {
            slot = i;
            break;
        }
    if (slot == USER_GPU_INTEL_HANDLE_MAX) return USER_ENOMEM;

    unsigned list_pages = (unsigned)((pages * sizeof(uintptr_t) + PAGE_SIZE - 1u) / PAGE_SIZE);
    uintptr_t *phys_pages = pages_alloc(list_pages, 1);
    if (!phys_pages) return USER_ENOMEM;
    for (unsigned i = 0; i < pages; ++i) {
        void *page = pages_alloc(1, 1);
        if (!page) {
            for (unsigned j = 0; j < i; ++j) pages_free((void *)phys_pages[j], 1);
            pages_free(phys_pages, list_pages);
            return USER_ENOMEM;
        }
        phys_pages[i] = (uintptr_t)page;
    }

    user_ptr cpu_addr = vm_map_device_pages(space, phys_pages, pages);
    if (!cpu_addr) {
        for (unsigned i = 0; i < pages; ++i) pages_free((void *)phys_pages[i], 1);
        pages_free(phys_pages, list_pages);
        return USER_ENOMEM;
    }

    req.handle = slot + 1u;
    req.address = cpu_addr;
    if (!vm_copy_to_user(space, address, &req, sizeof(req))) {
        uint64_t ep = vm_unmap_device_pages(space, cpu_addr, pages);
        process_room_freed(space, cpu_addr);
        /* Keep buffer as closed so pages wait for TLB quiescence before free. */
        c->buffers[slot] = (struct buffer){
            .used = true,
            .closed = true,
            .unmapped = true,
            .pages = pages,
            .phys_list_pages = list_pages,
            .phys_pages = phys_pages,
            .unmap_epoch = ep,
        };
        c->bytes += bytes;
        total_bytes += bytes;
        return USER_EFAULT;
    }

    c->buffers[slot] = (struct buffer){
        .used = true,
        .pages = pages,
        .phys_list_pages = list_pages,
        .phys_pages = phys_pages,
        .cpu_address = cpu_addr,
    };
    c->bytes += bytes;
    total_bytes += bytes;
    return 0;
}

static int close_buffer(struct gpu_client *c, uint32_t handle) {
    struct buffer *b = find_buffer(c, handle);
    if (!b) return USER_EINVAL;
    b->closed = true;
    reap_closed_buffers(c);
    return 0;
}

static int context_new(struct gpu_client *c) {
    for (unsigned i = 1; i <= USER_GPU_INTEL_CONTEXT_MAX; ++i) {
        if (c->contexts[i].used) continue;
        struct intel_hw_ctx *hw = intel_ctx_create(c->ppgtt, make_hw_id(c, i));
        if (!hw) return USER_ENOMEM;
        c->contexts[i] = (struct ctx_slot){.used = true, .hw = hw};
        return (int)i;
    }
    return USER_ENOMEM;
}

static int context_del(struct gpu_client *c, uint32_t ctx_id) {
    if (!ctx_id || ctx_id > USER_GPU_INTEL_CONTEXT_MAX || !c->contexts[ctx_id].used ||
        c->contexts[ctx_id].closing)
        return USER_EINVAL;
    c->contexts[ctx_id].closing = true;
    reap_closed_contexts(c);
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

static int submit_call(struct gpu_client *c, const struct vm_space *space, user_ptr address) {
    struct user_gpu_intel_submit s;
    if (!vm_copy_from_user(space, &s, address, sizeof(s))) return USER_EFAULT;
    if (!s.object_count || s.object_count > USER_GPU_INTEL_OBJECT_MAX || !s.batch_len ||
        (s.batch_offset & 3u) || (s.batch_len & 3u))
        return USER_EINVAL;
    if (c->count == QUEUE) return USER_EAGAIN;

    struct ctx_slot *slot = ensure_context(c, s.ctx_id);
    if (!slot) return USER_EINVAL;
    if (slot->banned) return USER_EIO;

    if (!vm_copy_from_user(space, submit_objects, s.objects,
                           (size_t)s.object_count * sizeof(submit_objects[0])))
        return USER_EFAULT;

    /* Validate all referenced BOs, GPU VAs, non-overlap, and locate the batch. */
    struct buffer *batch_buf = 0;
    for (unsigned i = 0; i < s.object_count; ++i) {
        struct user_gpu_intel_object *o = &submit_objects[i];
        struct buffer *b = find_buffer(c, o->handle);
        if (!b) return USER_EINVAL;
        uint64_t len = (uint64_t)b->pages * PAGE_SIZE;
        uint64_t va = 0;
        if (!normalize_gpu_va(o->gpu_address, len, &va)) return USER_EINVAL;
        o->gpu_address = va;
        for (unsigned j = 0; j < i; ++j) {
            if (submit_objects[j].handle == o->handle) return USER_EINVAL;
            struct buffer *other = &c->buffers[submit_objects[j].handle - 1u];
            if (ranges_overlap(va, len, submit_objects[j].gpu_address,
                               (uint64_t)other->pages * PAGE_SIZE))
                return USER_EINVAL;
        }
        submit_handles[i] = o->handle;
        if (o->handle == s.batch_handle) batch_buf = b;
    }
    if (!batch_buf) return USER_EINVAL;
    uint64_t batch_cap = (uint64_t)batch_buf->pages * PAGE_SIZE;
    if ((uint64_t)s.batch_offset > batch_cap || (uint64_t)s.batch_len > batch_cap - s.batch_offset)
        return USER_EINVAL;

    /* Softpin any newly placed or moved BOs into the client's 48-bit PPGTT. */
    for (unsigned i = 0; i < s.object_count; ++i) {
        const struct user_gpu_intel_object *o = &submit_objects[i];
        struct buffer *b = &c->buffers[o->handle - 1u];
        if (b->gpu_address == o->gpu_address) continue;
        uint64_t len = (uint64_t)b->pages * PAGE_SIZE;
        /* Refuse to overwrite another live pinned buffer's GPU VA range. */
        for (unsigned k = 0; k < USER_GPU_INTEL_HANDLE_MAX; ++k) {
            struct buffer *other = &c->buffers[k];
            if (!other->used || other == b || !other->gpu_address) continue;
            if (ranges_overlap(o->gpu_address, len, other->gpu_address,
                               (uint64_t)other->pages * PAGE_SIZE)) {
                /* If the other buffer is closed and idle, unmap it first. */
                if (other->closed && passed(c, other->last_fence)) {
                    intel_ppgtt_unmap(c->ppgtt, other->gpu_address, other->pages);
                    other->gpu_address = 0;
                    continue;
                }
                return USER_EINVAL;
            }
        }
        if (b->gpu_address) {
            if (!passed(c, b->last_fence)) return USER_EBUSY;
            intel_ppgtt_unmap(c->ppgtt, b->gpu_address, b->pages);
            b->gpu_address = 0;
        }
        if (!intel_ppgtt_map(c->ppgtt, o->gpu_address, b->phys_pages, b->pages, true))
            return USER_ENOMEM;
        b->gpu_address = o->gpu_address;
    }

    uint32_t fence = ++c->submitted;
    if (!fence) fence = ++c->submitted;
    for (unsigned i = 0; i < s.object_count; ++i)
        c->buffers[submit_handles[i] - 1u].last_fence = fence;

    unsigned tail = (c->head + c->count) % QUEUE;
    c->queue[tail] = (struct job){
        .fence = fence,
        .ctx_slot = s.ctx_id,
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
    if (op == USER_GPU_INTEL_STATUS) return status_call(c, space, address);
    if (op < USER_GPU_INTEL_NEW || op > USER_GPU_INTEL_CONTEXT_DEL || op == USER_GPU_INTEL_WAIT)
        return USER_EINVAL;
    if (broken && op != USER_GPU_INTEL_CLOSE && op != USER_GPU_INTEL_CONTEXT_DEL)
        return USER_ENODEV;
    if (!c && (op == USER_GPU_INTEL_CLOSE || op == USER_GPU_INTEL_CONTEXT_DEL)) return USER_EBADF;
    if (!c) {
        c = open_client(space);
        if (!c) return broken || !intel_gpu_available() ? USER_ENODEV : USER_ENOMEM;
        *state = c;
    }
    switch (op) {
        case USER_GPU_INTEL_NEW: return new_buffer(c, space, address);
        case USER_GPU_INTEL_CLOSE:
            if (address > UINT32_MAX) return USER_EINVAL;
            return close_buffer(c, (uint32_t)address);
        case USER_GPU_INTEL_SUBMIT: return submit_call(c, space, address);
        case USER_GPU_INTEL_CONTEXT_NEW: return context_new(c);
        case USER_GPU_INTEL_CONTEXT_DEL:
            if (address > UINT32_MAX) return USER_EINVAL;
            return context_del(c, (uint32_t)address);
        default: return USER_EINVAL;
    }
}

int gpu_client_wait(const struct gpu_client *c, const struct vm_space *space, user_ptr address,
                    uint32_t *fence, uint64_t *deadline) {
    struct user_gpu_intel_wait w;
    if (!vm_copy_from_user(space, &w, address, sizeof(w))) return USER_EFAULT;
    if (!intel_gpu_available() || broken) return USER_ENODEV;
    if (!c) return w.fence ? USER_EINVAL : USER_EBADF;
    uint32_t target = w.fence;
    if (!target) {
        if (!w.handle || w.handle > USER_GPU_INTEL_HANDLE_MAX) return USER_EINVAL;
        const struct buffer *b = &c->buffers[w.handle - 1u];
        if (!b->used || b->closed) return USER_EINVAL;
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
    return !c || broken || passed(c, fence);
}

void gpu_client_close(struct gpu_client **state) {
    struct gpu_client *c = *state;
    *state = 0;
    if (!c) return;
    c->closing = true;
    c->space = 0;
    if (c->buffers)
        for (unsigned i = 0; i < USER_GPU_INTEL_HANDLE_MAX; ++i)
            if (c->buffers[i].used) c->buffers[i].closed = true;
    /* Drop any queued jobs not currently executing on the GPU; keep submitted
     * intact so retiring the active job advances retired past dropped fences. */
    if (active_client != c) {
        c->count = 0;
        c->retired = c->submitted;
    } else if (c->count > 1) {
        c->count = 1;
    }
    finish_closing_client(c);
}

unsigned gpu_client_kept_pages(void) { return intel_gpu_kept_pages(); }
#endif
