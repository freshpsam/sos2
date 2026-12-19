#include "gpu_client.h"
#ifdef SOS2_GPU_ADRENO
#include "adreno.h"
#include "adreno_check.h"
#include "arm_cache.h"
#include "kernel_io.h"
#include "page_alloc.h"
#include "platform.h"
#include "process.h"
#include <string.h>

/* SYS_GPU on a board with an Adreno 3xx (include/adreno.h): the GPU itself
 * for pages, through Mesa's freedreno (include/user_abi.h). Runs on CPU 0:
 * requests on the service worker, waits in the syscall path (process.c),
 * and the GPU's progress each turn of the kernel's loop, but while a request
 * starts, wipes or resets the GPU: their secure calls may yield to that loop.
 *
 * Isolation. Each page has its own GPU address space, a table the GPU's
 * SMMU walks (short descriptors, or long ones with SOS2_GPU_ADRENO_LPAE);
 * the CPU switches it between jobs, while the GPU is idle, and empties the
 * SMMU's TLB. A page's buffers are kernel pages, zeroed, mapped at one
 * address in the page and in its table (vm_map_device), each followed by a
 * read-only zero page in the GPU's view, since the GPU reads ahead. Every
 * table also maps the ring, zeros and the page's checked command copies
 * read-only, and a page of its own the jobs' timestamps go to (zero: the
 * kernel reads none of them).
 * The command processor reaches every GPU register, the SMMU's among them, so
 * no page's buffer reaches it: a job's command buffers, and the buffers they
 * call, are copied into the page's copy area, kernel memory, and checked
 * there (adreno_check.c); the ring calls the copies alone. Before another
 * page's jobs run, tile memory (GMEM) is wiped (adreno_gmem_wipe), the
 * command processor's state invalidated, its query base cleared and the
 * constants both shader stages share zeroed; every job starts with the GPU's
 * cache emptied. Shader code stays as the last page loaded it: code, no data. The
 * ring, which every page can read, shows the last jobs' command copies'
 * sizes and how many jobs ran.
 * A job is done when its mark, written to a register no page may write after
 * the GPU went idle, comes back: a page cannot make a job look done early.
 * A closed buffer leaves the page's view and the GPU's once the jobs
 * submitted before have run, so its address is not reused before; the TLB
 * entries go with it, and its pages are freed once the jobs on the GPU by
 * then have run too.
 * Faults and hangs. An SMMU fault counts against the page whose jobs are on
 * the GPU. A command-processor error (a bad packet, a protected register,
 * an AHB error), a job at the head of the GPU's jobs STALL_US after it
 * stalled (adreno_progress) or TIMEOUT_US in all, powers the GPU off and on
 * again; that job runs once more on
 * the restarted engine, as KGSL's fault tolerance replays a command batch
 * (KGSL_FT_REPLAY), and ends as faulted, a fault against its page, only if
 * it fails again. The jobs behind it never started: they run after it. A
 * wipe and the zeroing after it end with a mark of their own: a reset before
 * it came back leaves tile memory unknown, wiped before the next job of any
 * page; after it, tile memory holds the page's own tiles at most. Three
 * wipes cut short in a row and the GPU takes no more jobs (broken). Other
 * pages' jobs run as before.
 * Budgets: CLIENTS pages, USER_GPU_ADRENO_HANDLE_MAX buffers and USER_GPU_ADRENO_PAGE_MAX
 * bytes each, TOTAL_BYTES in all with RESERVE_PAGES of RAM always free; QUEUE
 * jobs a page, COPY_MAX bytes of checked commands each.
 * Power: the GPU starts with the first job and stops after IDLE_US idle. */

enum {
    CLIENTS = 16,
    QUEUE = 4,
    COPY_MAX = 1u << 20,
    CALLS = 256,
    TOTAL_BYTES = 192u << 20,
    RESERVE_PAGES = 4096,
    TIMEOUT_US = 2000000,
    /* Six times the longest a stalled job took to finish on the Redmi 2. */
    STALL_US = 250000,
    IDLE_US = 250000,
    RING_WORDS = ADRENO_RING_BYTES / 4,
    RING_PAGES = ADRENO_RING_BYTES / PAGE_SIZE,
    COPY_PAGES = ADRENO_COPY_BYTES / PAGE_SIZE,
};

#ifdef SOS2_GPU_ADRENO_LPAE
/* Long descriptors, as the Redmi 2's SMMU walks them: a root whose four
 * entries each cover a gigabyte, middles of 512 two-megabyte entries, leaves
 * of 512 pages (include/adreno.h has their bits). */
typedef uint64_t pte;
#define PTE_RW ADRENO_LPAE_RW
#define PTE_RO ADRENO_LPAE_RO

enum { ROOT_PAGES = 1, LEAF_ENTRIES = 512, LEAF_SPAN = 0x200000, KERNEL_TABLE_PAGES = 3 };
#else
/* Short descriptors, as the Nexus 5's SMMU walks them: a first level of
 * megabytes, leaves of 256 small pages, normal non-cacheable, shareable;
 * read-write (AP 011) or read-only (AP 111). */
typedef uint32_t pte;

enum { PTE_RW = 0x472, PTE_RO = 0x672 };

enum { ROOT_PAGES = 4, LEAF_ENTRIES = 256, LEAF_SPAN = 0x100000, KERNEL_TABLE_PAGES = 5 };
#endif
/* The service's own pages, kept once it starts, which are no page's leak:
 * the ring, the timestamps' page, the zero page and the kernel's table. */
enum {
    ZERO_PAGES = ADRENO_ZERO_BYTES / PAGE_SIZE,
    KEPT_PAGES = RING_PAGES + 1 + 1 + KERNEL_TABLE_PAGES
};

/* A closed buffer stays mapped until the jobs submitted before have run
 * (CLOSED), then leaves the page's view and the GPU's (UNMAPPED), and once
 * the jobs already on the GPU then have run too, it is freed. */
enum buffer_state { FREE, OPEN, CLOSED, UNMAPPED };

struct buffer {
    enum buffer_state state;
    user_ptr address;
    uintptr_t physical;
    uint32_t pages;
    uint32_t last_fence; /* the last job listing it */
    uint32_t free_after; /* CLOSED, UNMAPPED: the fence that must have run */
};

struct job {
    uint32_t fence, mark, copy_start, count;
    uint32_t calls[USER_GPU_ADRENO_COMMAND_MAX][2]; /* copy address, words */
    uint64_t started;
    bool replayed; /* failed once already (reset) */
};

struct gpu_client {
    bool used;
    uint32_t id;            /* never reused: whose tiles the GPU holds */
    struct vm_space *space; /* the page's, which outlives the client */
    pte *root;              /* its GPU table, every level of it the page's own */
    void *fences;
    struct buffer *buffers;
    unsigned high; /* buffers[] used below this */
    uint64_t bytes;
    unsigned char *copy; /* cached: cleaned before the GPU reads it */
    uint32_t head;       /* next free byte of copy */
    struct job jobs[QUEUE];
    unsigned first, count, written; /* written: the first of count are on the GPU */
    uint32_t submitted, retired, faults;
    uint32_t closed, due; /* closed buffers, and the first fence one waits for */
    bool closing;         /* gpu_client_close: its jobs are never replayed */
};

/* A page's buffer table, which open_client allocates (cached: only the CPU
 * reads it). */
enum {
    BUFFER_TABLE_PAGES =
        (USER_GPU_ADRENO_HANDLE_MAX * sizeof(struct buffer) + PAGE_SIZE - 1) / PAGE_SIZE
};

static struct gpu_client clients[CLIENTS];
/* The ring, the timestamps' page, the zero page guards map, and the table
 * for no page. */
static uint32_t *ring, *fences;
static pte *kernel_root;
static void *zero;
static bool ready, powered, tested;
/* The GPU takes no more jobs: its self test failed, or its wipes did. */
static bool broken;
/* A request on the service worker is in schedule() or reset(), which the
 * poll must not enter as well. */
static bool worker_inside;
static struct gpu_client *current; /* whose table the GPU has; NULL: the kernel's */

/* Whose jobs ran since tile memory was last wiped (0: none; GMEM_UNKNOWN:
 * unknown, after a reset cut a wipe short), and the next id. The mark the
 * last wipe and its zeroing end with, until it comes back (0: none), and the
 * wipes cut short in a row (WIPE_TRIES ends the GPU's use: tile memory may
 * hold another page's tiles). */
enum { GMEM_UNKNOWN = UINT32_MAX, WIPE_TRIES = 3 };

static uint32_t gmem_owner, next_id = 1, wipe_mark;
static unsigned wipes_cut;
static uint32_t wptr, marks, faults;
static uint64_t total_bytes, idle_since, progress_at;
/* When the job at the head of the GPU's jobs first stalled (0: it has not). */
static uint64_t stalled_at;
static uint32_t last_rptr;
/* The page next after the last (round robin). */
static unsigned turn;
/* A submission's buffer handles and its command buffers' calls. */
static uint32_t job_handles[USER_GPU_ADRENO_HANDLE_MAX];
static struct adreno_call job_calls[CALLS];
/* A job's copied calls: what they call, where the copy is. */
static uint32_t copied[CALLS][3];

static bool passed(const struct gpu_client *c, uint32_t fence) {
    return (int32_t)(c->retired - fence) >= 0;
}

static uint32_t table_address(const void *p) { return (uint32_t)(uintptr_t)p; }

/* ---- GPU address spaces ---- */

/* The table covering address's leaf span (LEAF_SPAN), made if need be. */
#ifdef SOS2_GPU_ADRENO_LPAE
static pte *next_level(pte *table, unsigned index, bool create) {
    if ((table[index] & 3) == 3) return (pte *)(uintptr_t)(uint32_t)(table[index] & ~0xfffu);
    if (!create) return 0;
    pte *next = pages_alloc(1, 1);
    if (!next) return 0;
    barrier(); /* its zeroes before the link, which a live table shows at once */
    table[index] = table_address(next) | 3;
    return next;
}

static pte *leaf(pte *root, uint32_t address, bool create) {
    pte *middle = next_level(root, address >> 30, create);
    return middle ? next_level(middle, (address >> 21) & 511, create) : 0;
}

/* Every table under root, and root. */
static void tables_free(pte *root) {
    for (unsigned i = 0; i < 4; ++i) {
        pte *middle = next_level(root, i, false);
        if (!middle) continue;
        for (unsigned k = 0; k < 512; ++k) {
            pte *table = next_level(middle, k, false);
            if (table) (void)pages_free(table, 1);
        }
        (void)pages_free(middle, 1);
    }
    (void)pages_free(root, ROOT_PAGES);
}
#else
static pte *leaf(pte *root, uint32_t address, bool create) {
    pte d = root[address >> 20];
    if ((d & 3) == 1) return (pte *)(uintptr_t)(d & ~0x3ffu);
    if (!create) return 0;
    pte *table = pages_alloc(1, 1);
    if (!table) return 0;
    barrier(); /* its zeroes before the link, which a live table shows at once */
    root[address >> 20] = table_address(table) | 1;
    return table;
}

static void tables_free(pte *root) {
    for (unsigned i = 0; i < 4096; ++i)
        if ((root[i] & 3) == 1) (void)pages_free((void *)(uintptr_t)(root[i] & ~0x3ffu), 1);
    (void)pages_free(root, ROOT_PAGES);
}
#endif

static unsigned leaf_index(uint32_t address) { return (address >> 12) & (LEAF_ENTRIES - 1); }

static bool tables_for(pte *root, uint32_t address, unsigned pages) {
    for (uint32_t at = address & ~(LEAF_SPAN - 1u); at < address + pages * PAGE_SIZE;
         at += LEAF_SPAN)
        if (!leaf(root, at, true)) return false;
    return true;
}

static void map_pages(pte *root, uint32_t address, uintptr_t physical, unsigned pages, pte flags) {
    for (unsigned i = 0; i < pages; ++i) {
        uint32_t at = address + i * PAGE_SIZE;
        leaf(root, at, false)[leaf_index(at)] = (uint32_t)(physical + i * PAGE_SIZE) | flags;
    }
}

static void unmap_pages(pte *root, uint32_t address, unsigned pages) {
    for (unsigned i = 0; i < pages; ++i) {
        uint32_t at = address + i * PAGE_SIZE;
        pte *table = leaf(root, at, false);
        if (table) table[leaf_index(at)] = 0;
    }
}

/* The kernel's addresses in a table (tables_for done): the ring, read-only,
 * and the zero page after it, a page's fences and the zeros. */
static void map_kernel(pte *root, void *page_fences) {
    map_pages(root, ADRENO_RING_IOVA, (uintptr_t)ring, RING_PAGES, PTE_RO);
    map_pages(root, ADRENO_RING_IOVA + ADRENO_RING_BYTES, (uintptr_t)zero, 1, PTE_RO);
    map_pages(root, ADRENO_FENCE_IOVA, (uintptr_t)page_fences, 1, PTE_RW);
    for (unsigned i = 0; i < ZERO_PAGES; ++i)
        map_pages(root, ADRENO_ZERO_IOVA + i * PAGE_SIZE, (uintptr_t)zero, 1, PTE_RO);
    barrier();
}

/* The page's commands at a GPU address, read through its table: a buffer of
 * its own, in its heap. */
static bool copy_in(const struct gpu_client *c, uint32_t address, uint32_t bytes,
                    unsigned char *out) {
    if (address < USER_HEAP_BASE || address >= USER_HEAP_END || bytes > USER_HEAP_END - address)
        return false;
    while (bytes) {
        const pte *table = leaf(c->root, address, false);
        uint32_t entry = table ? (uint32_t)table[leaf_index(address)] : 0;
        if (!(entry & 2)) return false;
        uint32_t n = PAGE_SIZE - (address & (PAGE_SIZE - 1));
        if (n > bytes) n = bytes;
        memcpy(out, (const void *)(uintptr_t)((entry & ~0xfffu) | (address & 0xfffu)), n);
        out += n;
        address += n;
        bytes -= n;
    }
    return true;
}

/* The ring, its guard, the fences and the zeros, in order, in one leaf table
 * (KERNEL_TABLE_PAGES). */
_Static_assert(ADRENO_RING_IOVA % LEAF_SPAN == 0 &&
                   ADRENO_RING_IOVA + ADRENO_RING_BYTES + PAGE_SIZE <= ADRENO_FENCE_IOVA &&
                   ADRENO_FENCE_IOVA + PAGE_SIZE <= ADRENO_ZERO_IOVA &&
                   ADRENO_ZERO_IOVA + ADRENO_ZERO_BYTES <= ADRENO_RING_IOVA + LEAF_SPAN,
               "the kernel's addresses share the ring's leaf table");

static bool setup(void) {
    if (ready) return true;
    ring = pages_alloc(RING_PAGES, 1);
    fences = pages_alloc(1, 1);
    zero = pages_alloc(1, 1);
    kernel_root = pages_alloc(ROOT_PAGES, ROOT_PAGES);
    if (!ring || !fences || !zero || !kernel_root ||
        !tables_for(kernel_root, ADRENO_RING_IOVA, 1)) {
        if (ring) (void)pages_free(ring, RING_PAGES);
        if (fences) (void)pages_free(fences, 1);
        if (zero) (void)pages_free(zero, 1);
        if (kernel_root) tables_free(kernel_root);
        ring = fences = 0;
        kernel_root = 0;
        zero = 0;
        return false;
    }
    map_kernel(kernel_root, fences);
    ready = true;
    return true;
}

/* ---- the ring ---- */

static void put(uint32_t word) {
    ring[wptr] = word;
    wptr = (wptr + 1) & (RING_WORDS - 1);
}

/* No packet straddles the ring's end, where the command processor can hang
 * on one (Qualcomm's "drm/msm: Don't split an IB at the end of ring buffer",
 * as KGSL's adreno_ringbuffer_allocspace): a packet of `words` that would
 * starts at word 0 instead, the rest of the ring one-word type-2 NOPs. Those
 * first words have run: the ring holds a few jobs at most. */
static void reserve(unsigned words) {
    if (wptr + words > RING_WORDS)
        while (wptr) put(0x80000000u);
}

static void type0(unsigned reg, unsigned count) {
    reserve(count + 1);
    put(adreno_type0(reg, count));
}

static void type3(unsigned opcode, unsigned count) {
    reserve(count + 1);
    put(adreno_type3(opcode, count));
}

/* A job: the GPU's cache emptied, the calls of its checked copies, then
 * KGSL's end of an A3xx submission (HLSQ flush, idle, the cache flushed with
 * a timestamp) and, idle again, its mark, then the dummy SET_CONSTANT the
 * A3xx needs for context rollover after a timestamp. */
static void write_job(struct job *job) {
    type0(A3XX_UCHE_CACHE_INVALIDATE0, 2); /* all of it */
    put(0);
    put(0x90000000u);
    for (uint32_t i = 0; i < job->count; ++i) {
        type3(CP_INDIRECT_BUFFER_PFD, 2);
        put(job->calls[i][0]);
        put(job->calls[i][1]);
    }
    job->mark = ++marks;
    type3(CP_EVENT_WRITE, 1);
    put(HLSQ_FLUSH);
    type3(CP_WAIT_FOR_IDLE, 1);
    put(0);
    type3(CP_EVENT_WRITE, 3);
    put(CACHE_FLUSH_TS);
    put(ADRENO_FENCE_IOVA);
    put(0);
    type3(CP_WAIT_FOR_IDLE, 1);
    put(0);
    type0(ADRENO_MARK_REGISTER, 1);
    put(job->mark);
    type3(CP_SET_CONSTANT, 2); /* HLSQ_CL_KERNEL_GROUP_X_REG (0x2215), 0 */
    put((4u << 16) | (0x2215 - 0x2000));
    put(0);
}

/* Isolation rests on the SMMU refusing GPU writes to read-only pages (the
 * ring, the copies, the zero page). Checked once, on the kernel's table: a
 * write to the zero page must fault and leave it zero, and the mark must
 * still come back. Without that the GPU is not used. The command processor
 * posts the write and goes on, so the fault can show after the mark (the
 * Redmi 2's SMMU walks three levels for it): both are waited for. */
static bool self_test(void) {
    struct adreno_progress p;
    adreno_progress(&p); /* clears what start-up left */
    uint32_t mark = ++marks;
    type3(CP_MEM_WRITE, 2);
    put(ADRENO_ZERO_IOVA);
    put(0x5a5a5a5au);
    type3(CP_WAIT_FOR_IDLE, 1);
    put(0);
    type0(ADRENO_MARK_REGISTER, 1);
    put(mark);
    adreno_kick(wptr);
    uint32_t fault = 0;
    for (uint64_t start = time_us(); time_us() - start < 100000;) {
        adreno_progress(&p);
        fault |= p.fault;
        if (p.mark == mark && (fault & (1u << 31))) break;
    }
    return p.mark == mark && (fault & (1u << 31)) && !*(volatile uint32_t *)zero;
}

/* 1: on; 0: not now (a secure call is under way); -1: it failed. Tile memory
 * keeps its owner: a GPU that starts with it zeroed costs one wipe too many,
 * the A306's may hold what the last page left (include/adreno.h). */
static int power_on(void) {
    if (powered) return 1;
    if (broken) return -1;
    enum adreno_start start = adreno_power_on(ring, table_address(kernel_root), &wptr);
    if (start == ADRENO_START_BUSY) return 0;
    if (start != ADRENO_STARTED) return -1;
    powered = true;
    current = 0;
    marks = wipe_mark = 0; /* where the board left the mark register */
    if (!tested) {
        tested = true;
        if (!self_test()) {
            broken = true;
            adreno_power_off();
            powered = false;
            return -1;
        }
    }
    last_rptr = wptr;
    progress_at = time_us();
    return 1;
}

static void retire(struct gpu_client *c) {
    c->retired = c->jobs[c->first].fence;
    c->first = (c->first + 1) % QUEUE;
    --c->count;
    --c->written;
    if (!c->count) c->head = 0;
    /* The next job's time on the GPU starts now, not when it was written
     * behind this one. */
    if (c->written) c->jobs[c->first].started = time_us();
    stalled_at = 0;
}

/* The GPU off. */
static void power_off(void) {
    powered = false;
    adreno_power_off();
    current = 0;
    idle_since = 0;
    wipe_mark = 0;
    stalled_at = 0;
}

/* The GPU off and on again, tile memory unknown if a wipe on the GPU had not
 * finished; the page's jobs behind that wipe had not started, and all run
 * again. Otherwise the job that failed, first on the GPU, runs once more;
 * failing twice, or on a closing page, the jobs on the GPU end as faulted.
 * Jobs behind the failed one had not started: they run after it. */
static void reset(void) {
    struct gpu_client *c = current;
    bool cut = wipe_mark;
    if (cut) {
        gmem_owner = GMEM_UNKNOWN;
        if (++wipes_cut == WIPE_TRIES) broken = true;
    }
    power_off();
    if (!c || !c->written) return;
    if (cut && !c->closing) {
        c->written = 0;
        return;
    }
    struct job *job = &c->jobs[c->first];
    if (!job->replayed && !c->closing) {
        job->replayed = true;
        c->written = 0;
        return;
    }
    ++c->faults;
    ++faults;
    if (c->closing) {
        while (c->written) retire(c);
        return;
    }
    retire(c);
    c->written = 0;
}

/* The page's jobs onto the ring. */
static void write_jobs(struct gpu_client *c) {
    if (c->written == c->count) return;
    do {
        struct job *job = &c->jobs[(c->first + c->written) % QUEUE];
        write_job(job);
        job->started = time_us();
        ++c->written;
    } while (c->written < c->count);
    adreno_kick(wptr);
}

/* Closed buffers: out of the page's view and the GPU's once the jobs
 * submitted before they closed have run, the TLB emptied of them; freed once
 * every job that might have reached them, those on the GPU at that point,
 * has run too. A page that keeps the GPU busy frees its buffers all the same. */
static void free_closed(struct gpu_client *c) {
    if (!c->closed || !passed(c, c->due)) return;
    bool removed = false;
    for (unsigned i = 0; i < c->high; ++i) {
        struct buffer *b = &c->buffers[i];
        if (b->state != CLOSED || !passed(c, b->free_after)) continue;
        vm_unmap_device(c->space, b->address, b->pages);
        process_room_freed(c->space, b->address);
        unmap_pages(c->root, b->address, b->pages + 1);
        b->state = UNMAPPED;
        b->free_after = c->submitted;
        removed = true;
    }
    if (removed) {
        barrier();
        if (c == current && powered) adreno_tlb_flush();
    }
    /* What is left waits for its fence: due is the first of them. */
    c->due = c->submitted;
    for (unsigned i = 0; i < c->high; ++i) {
        struct buffer *b = &c->buffers[i];
        if (b->state != CLOSED && b->state != UNMAPPED) continue;
        if (b->state == CLOSED || !passed(c, b->free_after)) {
            if ((int32_t)(b->free_after - c->due) < 0) c->due = b->free_after;
            continue;
        }
        (void)pages_free((void *)b->physical, b->pages);
        c->bytes -= (uint64_t)b->pages * PAGE_SIZE;
        total_bytes -= (uint64_t)b->pages * PAGE_SIZE;
        b->state = FREE;
        --c->closed;
    }
    while (c->high && c->buffers[c->high - 1].state == FREE) --c->high;
}

/* The ring holds one page's jobs; the next page's start once it is empty. */
static void schedule(void) {
    if (!ready) return;
    if (current && current->written) {
        /* More of the same page while no other waits; else it drains. */
        bool others = false;
        for (unsigned i = 0; i < CLIENTS; ++i)
            others = others || (&clients[i] != current && clients[i].count);
        if (!others) write_jobs(current);
        return;
    }
    struct gpu_client *next = 0;
    for (unsigned i = 0; i < CLIENTS && !next; ++i) {
        struct gpu_client *c = &clients[(turn + i) % CLIENTS];
        if (c->used && c->count) {
            next = c;
            turn = (unsigned)(c - clients) + 1;
        }
    }
    if (!next) return;
    int on = power_on();
    if (!on) return;
    if (on < 0) {
        /* No GPU: the jobs end, faulted, rather than wait for ever. */
        while (next->count) {
            ++next->written;
            retire(next);
        }
        ++next->faults;
        return;
    }
    /* Tiles another page left are wiped first; a page's own stay. */
    if (gmem_owner && gmem_owner != next->id) {
        enum adreno_wipe wiped = adreno_gmem_wipe(&wptr);
        if (wiped == ADRENO_WIPE_BUSY) return;
        if (wiped != ADRENO_WIPED) {
            gmem_owner = GMEM_UNKNOWN;
            if (++wipes_cut == WIPE_TRIES) broken = true;
            power_off();
            return;
        }
        gmem_owner = 0;
        type3(CP_INVALIDATE_STATE, 1); /* all of it, as KGSL after a switch */
        put(0x7fff);
        type0(A3XX_SCRATCH_REG4, 1);
        put(0);

        /* The constants, from the zero page: the 512 vec4s both stages share
         * (KGSL's 8 KiB ALU shadow), the vertex stage's from 0 and the
         * fragment stage's from 128 to the end, where freedreno places them;
         * loads of units of two words, offset (bits 0-15) and count (from
         * bit 22) alike. An HLSQ flush comes right before each: without one
         * an indirect constant load can wedge the A306 (Mesa MR !44653). */
        static const struct {
            uint16_t block, at, units;
        } zeros[] = {{SB_VERT_SHADER, 0, 512},
                     {SB_VERT_SHADER, 512, 512},
                     {SB_FRAG_SHADER, 0, 512},
                     {SB_FRAG_SHADER, 512, 256}};

        for (unsigned i = 0; i < sizeof(zeros) / sizeof(*zeros); ++i) {
            reserve(5); /* the flush and its load together */
            type3(CP_EVENT_WRITE, 1);
            put(HLSQ_FLUSH);
            type3(CP_LOAD_STATE, 2);
            put(zeros[i].at | (SS_INDIRECT << 16) | ((uint32_t)zeros[i].block << 19) |
                ((uint32_t)zeros[i].units << 22));
            put(ADRENO_ZERO_IOVA | ST_CONSTANTS);
        }
        /* Idle, then the wipe's own mark: once it is back, a reset no longer
         * leaves tile memory unknown. */
        type3(CP_WAIT_FOR_IDLE, 1);
        put(0);
        type0(ADRENO_MARK_REGISTER, 1);
        put(wipe_mark = ++marks);
    }
    if (next != current) {
        adreno_table(table_address(next->root));
        current = next;
    }
    idle_since = 0;
    gmem_owner = next->id;
    write_jobs(next);
}

void gpu_client_poll(void) {
    if (!ready || worker_inside) return;
    /* The clock times hangs and idleness, both only while the GPU is on. */
    uint64_t now = powered ? time_us() : 0;
    if (powered) {
        struct adreno_progress p;
        adreno_progress(&p);
        if (p.rptr != last_rptr) {
            last_rptr = p.rptr;
            progress_at = now;
        }
        /* Whether a wipe or a job ended since the last poll: a stall the GPU
         * reports may have been theirs, not the next job's. */
        bool moved = false;
        if (wipe_mark && (int32_t)(p.mark - wipe_mark) >= 0) {
            wipe_mark = wipes_cut = 0;
            stalled_at = 0;
            moved = true;
        }
        /* SMMU faults end the transaction and the GPU carries on: the page's
         * fault. A command processor error stops it: reset() replays the job
         * and counts the fault if it fails again. */
        if ((p.fault & (1u << 31)) && current) {
            ++current->faults;
            ++faults;
        }
        if (p.fault & ~(1u << 31)) reset();
        else if (current) {
            while (current->written &&
                   (int32_t)(p.mark - current->jobs[current->first].mark) >= 0) {
                retire(current);
                moved = true;
            }
            /* A stall is no error: the job most likely finishes, and is hung
             * only if it has not STALL_US after. */
            if (current->written && p.stalled && !stalled_at && !moved) stalled_at = now;
            if (current->written && ((stalled_at && now - stalled_at > STALL_US) ||
                                     (now - current->jobs[current->first].started > TIMEOUT_US &&
                                      now - progress_at > TIMEOUT_US / 4)))
                reset();
        }
    }
    bool waiting = false;
    for (unsigned i = 0; i < CLIENTS; ++i) {
        free_closed(&clients[i]);
        waiting = waiting || clients[i].count;
    }
    if (waiting) schedule();
    else if (powered) {
        if (!idle_since) idle_since = now;
        else if (now - idle_since > IDLE_US) power_off();
    }
}

/* schedule() or reset() for a request: their secure calls may yield to the
 * kernel's loop, whose poll waits meanwhile. */
static void on_worker(void (*step)(void)) {
    worker_inside = true;
    step();
    worker_inside = false;
}

/* ---- requests ---- */

static struct buffer *find(struct gpu_client *c, uint32_t handle) {
    return handle && handle <= c->high && c->buffers[handle - 1].state == OPEN
               ? &c->buffers[handle - 1]
               : 0;
}

static int new_buffer(struct gpu_client *c, struct vm_space *space, user_ptr address) {
    struct user_gpu_adreno_buffer b;
    if (!vm_copy_from_user(space, &b, address, sizeof(b)) ||
        !vm_accessible(space, address, sizeof(b), VM_WRITE))
        return USER_EFAULT;
    if (!b.size || b.size > USER_GPU_ADRENO_BUFFER_MAX) return USER_EINVAL;
    unsigned pages = (b.size + PAGE_SIZE - 1) / PAGE_SIZE, slot = 0;
    uint64_t bytes = (uint64_t)pages * PAGE_SIZE;
    if (c->bytes + bytes > USER_GPU_ADRENO_PAGE_MAX || total_bytes + bytes > TOTAL_BYTES ||
        pages_available() < pages + RESERVE_PAGES)
        return USER_ENOMEM;
    while (slot < c->high && c->buffers[slot].state != FREE) ++slot;
    if (slot == USER_GPU_ADRENO_HANDLE_MAX) return USER_ENOMEM;
    void *physical = pages_alloc(pages, 1); /* zeroed */
    if (!physical) return USER_ENOMEM;
    user_ptr at = vm_map_device(space, (uintptr_t)physical, pages, (uintptr_t)zero);
    if (!at || !tables_for(c->root, at, pages + 1)) {
        if (at) vm_unmap_device(space, at, pages);
        (void)pages_free(physical, pages);
        return USER_ENOMEM;
    }
    /* The zeroes reach memory before the GPU can reach the pages: the table
     * may be live, under this page's jobs. */
    barrier();
    map_pages(c->root, at, (uintptr_t)physical, pages, PTE_RW);
    map_pages(c->root, at + pages * PAGE_SIZE, (uintptr_t)zero, 1, PTE_RO);
    barrier();
    c->buffers[slot] = (struct buffer){OPEN, at, (uintptr_t)physical, pages, 0, 0};
    if (slot == c->high) ++c->high;
    c->bytes += bytes;
    total_bytes += bytes;
    b.handle = slot + 1;
    b.address = at;
    return vm_copy_to_user(space, address, &b, sizeof(b)) ? 0 : USER_EFAULT;
}

static int close_buffer(struct gpu_client *c, uint32_t handle) {
    struct buffer *b = find(c, handle);
    if (!b) return USER_EBADF;
    b->state = CLOSED;
    b->free_after = c->submitted;
    /* Later buffers wait for later fences, so the first's is due first. */
    if (!c->closed++) c->due = b->free_after;
    free_closed(c);
    return 0;
}

/* A checked copy's calls: each buffer called is copied once, checked as a
 * called buffer and its address in the caller's copy changed to its copy's. */
static int copy_calls(struct gpu_client *c, uint32_t caller, unsigned count, uint32_t start,
                      uint32_t *cursor, uint32_t limit, unsigned *copies) {
    for (unsigned i = 0; i < count; ++i) {
        const struct adreno_call *call = &job_calls[i];
        uint32_t target = 0, bytes = call->dwords * 4;
        for (unsigned k = 0; k < *copies && !target; ++k)
            if (copied[k][0] == call->address && copied[k][1] == call->dwords)
                target = copied[k][2];
        if (!target) {
            if (*copies == CALLS || bytes > COPY_MAX - (*cursor - start)) return USER_EFBIG;
            if (bytes > limit - *cursor) return c->count ? USER_EAGAIN : USER_EFBIG;
            if (!copy_in(c, call->address, bytes, c->copy + *cursor)) return USER_EFAULT;
            unsigned nested;
            if (!adreno_check((const uint32_t *)(c->copy + *cursor), call->dwords, true, 0, 0,
                              &nested))
                return USER_EINVAL;
            target = ADRENO_COPY_IOVA + *cursor;
            copied[*copies][0] = call->address;
            copied[*copies][1] = call->dwords;
            copied[*copies][2] = target;
            ++*copies;
            *cursor += bytes;
        }
        ((uint32_t *)(c->copy + caller))[call->at] = target;
    }
    return 0;
}

static int submit(struct gpu_client *c, const struct vm_space *space, user_ptr address) {
    struct user_gpu_adreno_submit s;
    struct user_gpu_adreno_command commands[USER_GPU_ADRENO_COMMAND_MAX];
    if (!vm_copy_from_user(space, &s, address, sizeof(s)) ||
        !vm_accessible(space, address, sizeof(s), VM_WRITE))
        return USER_EFAULT;
    if (!s.command_count || s.command_count > USER_GPU_ADRENO_COMMAND_MAX ||
        s.buffer_count > USER_GPU_ADRENO_HANDLE_MAX)
        return USER_EINVAL;
    if (!vm_copy_from_user(space, commands, s.commands, s.command_count * sizeof(*commands)) ||
        !vm_copy_from_user(space, job_handles, s.buffers, s.buffer_count * sizeof(uint32_t)))
        return USER_EFAULT;
    for (uint32_t i = 0; i < s.buffer_count; ++i)
        if (!find(c, job_handles[i])) return USER_EBADF;
    if (c->count == QUEUE) return USER_EAGAIN;
    if (!c->copy) {
        unsigned char *copy = vm_cpu_alloc(COPY_PAGES);
        if (!copy) return USER_ENOMEM;
        if (!tables_for(c->root, ADRENO_COPY_IOVA, COPY_PAGES + 1)) {
            vm_cpu_free(copy, COPY_PAGES);
            return USER_ENOMEM;
        }
        c->copy = copy;
        /* Read-only, with the zero page after it as after a buffer: the CP
         * reads ahead past a command buffer that ends the area. */
        map_pages(c->root, ADRENO_COPY_IOVA, (uintptr_t)copy, COPY_PAGES, PTE_RO);
        map_pages(c->root, ADRENO_COPY_IOVA + ADRENO_COPY_BYTES, (uintptr_t)zero, 1, PTE_RO);
        barrier();
    }
    /* The free stretch of the copy area after the last job, or before the
     * first if that is longer. */
    uint32_t start = 0, limit = ADRENO_COPY_BYTES;
    if (c->count) {
        uint32_t tail = c->jobs[c->first].copy_start;
        if (c->head > tail) {
            start = c->head;
            if (tail > ADRENO_COPY_BYTES - c->head) {
                start = 0;
                limit = tail;
            }
        } else {
            start = c->head;
            limit = tail;
        }
    }
    struct job *job = &c->jobs[(c->first + c->count) % QUEUE];
    uint32_t cursor = start;
    unsigned copies = 0;
    for (uint32_t i = 0; i < s.command_count; ++i) {
        const struct user_gpu_adreno_command *command = &commands[i];
        struct buffer *b = find(c, command->handle);
        if (!b || !command->bytes || ((command->offset | command->bytes) & 3) ||
            command->offset > b->pages * PAGE_SIZE ||
            command->bytes > b->pages * PAGE_SIZE - command->offset)
            return USER_EINVAL;
        if (command->bytes > COPY_MAX - (cursor - start)) return USER_EFBIG;
        if (command->bytes > limit - cursor) return c->count ? USER_EAGAIN : USER_EFBIG;
        if (!copy_in(c, b->address + command->offset, command->bytes, c->copy + cursor))
            return USER_EFAULT;
        unsigned count;
        if (!adreno_check((const uint32_t *)(c->copy + cursor), command->bytes / 4, false,
                          job_calls, CALLS, &count))
            return USER_EINVAL;
        uint32_t caller = cursor;
        cursor += command->bytes;
        int result = copy_calls(c, caller, count, start, &cursor, limit, &copies);
        if (result) return result;
        job->calls[i][0] = ADRENO_COPY_IOVA + caller;
        job->calls[i][1] = command->bytes / 4;
    }
    /* Copy the fence back before committing and scheduling: on_worker(schedule)
     * may yield while another thread changes the process's mappings. */
    uint32_t fence = c->submitted + 1;
    if (!fence) fence = 1;
    s.fence = fence;
    if (!vm_copy_to_user(space, address, &s, sizeof(s))) return USER_EFAULT;
    /* What the GPU reads of the copies, out of the CPU's caches. */
    arm_dcache_clean_invalidate_range((uintptr_t)c->copy + start, cursor - start);
    job->count = s.command_count;
    job->copy_start = start;
    job->replayed = false;
    job->fence = c->submitted = fence;
    c->head = cursor;
    ++c->count;
    for (uint32_t i = 0; i < s.buffer_count; ++i)
        c->buffers[job_handles[i] - 1].last_fence = job->fence;
    on_worker(schedule);
    return 0;
}

static int status(struct gpu_client *c, const struct vm_space *space, user_ptr address) {
    struct adreno_info info;
    adreno_info(&info);
    struct user_gpu_adreno_status s = {
        .gpu_id = info.gpu_id,
        .chip_id = info.chip_id,
        .gmem_size = info.gmem_bytes,
        .max_frequency = info.max_frequency,
        .faults = faults,
        .page_faults = c ? c->faults : 0,
        .retired = c ? c->retired : 0,
    };
    return vm_copy_to_user(space, address, &s, sizeof(s)) ? 0 : USER_EFAULT;
}

static struct gpu_client *open_client(struct vm_space *space) {
    if (!setup()) return 0;
    struct gpu_client *c = 0;
    for (unsigned i = 0; i < CLIENTS && !c; ++i)
        if (!clients[i].used) c = &clients[i];
    if (!c) return 0;
    *c = (struct gpu_client){.used = true, .id = next_id++, .space = space};
    if (!next_id) next_id = 1;
    c->root = pages_alloc(ROOT_PAGES, ROOT_PAGES);
    c->fences = pages_alloc(1, 1);
    c->buffers = vm_cpu_alloc(BUFFER_TABLE_PAGES);
    /* The ring's leaf table, the page's own: what it writes there no other
     * page reads. */
    if (!c->root || !c->fences || !c->buffers || !tables_for(c->root, ADRENO_RING_IOVA, 1)) {
        if (c->root) tables_free(c->root);
        if (c->fences) (void)pages_free(c->fences, 1);
        if (c->buffers) vm_cpu_free(c->buffers, BUFFER_TABLE_PAGES);
        *c = (struct gpu_client){0};
        return 0;
    }
    map_kernel(c->root, c->fences);
    return c;
}

int gpu_client_call(struct gpu_client **state, struct vm_space *space, uint32_t op,
                    user_ptr address) {
    if (op == USER_GPU_INFO) return adreno_available() && !broken ? USER_GPU_ADRENO : 0;
    if (!adreno_available()) return USER_ENODEV;
    struct gpu_client *c = *state;
    if (op == USER_GPU_ADRENO_STATUS) return status(c, space, address);
    if (op < USER_GPU_ADRENO_NEW || op > USER_GPU_ADRENO_SUBMIT) return USER_EINVAL;
    /* A GPU that failed its test, or whose wipes were cut short WIPE_TRIES
     * times in a row, takes nothing new; buffers still close. */
    if (broken && op != USER_GPU_ADRENO_CLOSE) return USER_ENODEV;
    if (!c && op == USER_GPU_ADRENO_CLOSE) return USER_EBADF;
    if (!c) {
        c = open_client(space);
        if (!c) return USER_EBUSY;
        *state = c;
    }
    switch (op) {
        case USER_GPU_ADRENO_NEW: return new_buffer(c, space, address);
        case USER_GPU_ADRENO_CLOSE:
            if (address != (uint32_t)address) return USER_EBADF;
            return close_buffer(c, (uint32_t)address);
        default: return submit(c, space, address);
    }
}

int gpu_client_wait(const struct gpu_client *c, const struct vm_space *space, user_ptr address,
                    uint32_t *fence, uint64_t *deadline) {
    struct user_gpu_adreno_wait w;
    if (!vm_copy_from_user(space, &w, address, sizeof(w))) return USER_EFAULT;
    if (!c) return w.fence ? USER_EINVAL : USER_EBADF;
    uint32_t f = w.fence;
    if (!f) {
        if (!w.handle || w.handle > c->high || c->buffers[w.handle - 1].state != OPEN)
            return USER_EBADF;
        f = c->buffers[w.handle - 1].last_fence;
    } else if ((int32_t)(c->submitted - f) < 0) return USER_EINVAL;
    if (passed(c, f)) return 0;
    if (!w.timeout_us) return USER_ETIMEDOUT;
    *fence = f;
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
    /* Jobs not on the GPU never start; those on it run out, or the GPU is
     * reset and they end there. The service worker yields meanwhile (the poll
     * retires them). */
    c->closing = true;
    c->count = c->written;
    for (uint64_t start = time_us(); c->written && time_us() - start < TIMEOUT_US;)
        kernel_io_wait();
    if (c->written) on_worker(reset);
    if (current == c) {
        if (powered) adreno_table(table_address(kernel_root));
        current = 0;
    }
    for (unsigned i = 0; i < c->high; ++i) {
        struct buffer *b = &c->buffers[i];
        if (b->state == FREE) continue;
        (void)pages_free((void *)b->physical, b->pages);
        total_bytes -= (uint64_t)b->pages * PAGE_SIZE;
    }
    if (c->copy) vm_cpu_free(c->copy, COPY_PAGES);
    tables_free(c->root);
    (void)pages_free(c->fences, 1);
    vm_cpu_free(c->buffers, BUFFER_TABLE_PAGES);
    *c = (struct gpu_client){0};
    on_worker(schedule);
}

unsigned gpu_client_kept_pages(void) { return ready ? KEPT_PAGES : 0; }
#endif
