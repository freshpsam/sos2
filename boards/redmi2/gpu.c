/* The Redmi 2's Adreno 306 for the GPU service (include/adreno.h), which
 * runs pages' WebGL on it, as the Nexus 5's Adreno 330 (boards/nexus5/
 * gpu.c): on with the service's first job, off after it has been idle. The
 * CPU draws the screen and paints pages, both faster than the A306 does
 * (docs/gpu.md). At boot the GPU starts once on its own arena and must pass
 * its tile memory's self test; then it goes off until a job wants it. */
#include "redmi2_adreno.h"
#include "a306.h"
#include "adreno.h"
#include "page_alloc.h"
#include "platform.h"
#include "qcom_scm.h"
#include "runtime_files.h"

static struct adreno_device gpu;
/* Pages may use the GPU: it started at boot and passed its self test. */
static bool available;
/* The service has it on; table_failed: a table switch or TLB flush while it
 * was did not take, so no job may run until it is reset. */
static bool on, table_failed;

static uint32_t io_read(void *p, uintptr_t a) {
    (void)p;
    return mmio_read32(a);
}

static void io_write(void *p, uintptr_t a, uint32_t v) {
    (void)p;
    mmio_write32(a, v);
}

static uint64_t io_now(void *p) {
    (void)p;
    return time_us();
}

static void io_barrier(void *p) {
    (void)p;
    barrier();
}

static bool io_restore(void *p, unsigned cb) {
    (void)p;
    return qcom_scm_gpu_restore(cb);
}

void redmi2_adreno_init(void) {
    if (gpu.attempted) return;
    const struct runtime_file *pm4 = runtime_file_find("/firmware/adreno/a300_pm4.fw");
    const struct runtime_file *pfp = runtime_file_find("/firmware/adreno/a300_pfp.fw");
    if (!pm4 || !pfp ||
        !adreno_firmware_valid(runtime_file_data(pm4), pm4->size, runtime_file_data(pfp),
                               pfp->size))
        return;
    void *memory = pages_alloc(ADRENO_ARENA_SIZE / PAGE_SIZE, 1);
    if (!memory) return;
    struct adreno_io io = {0, io_read, io_write, io_now, io_barrier, io_restore};
    /* Off once its tile memory has passed: the next start is the service's. */
    if (adreno_init(&gpu, &io, memory, runtime_file_data(pm4), pm4->size, runtime_file_data(pfp),
                    pfp->size) &&
        adreno_gmem_selftest(&gpu) && adreno_slumber(&gpu)) {
        available = true;
        return;
    }
    adreno_disable(&gpu);
    /* Once powered, even a failed reset may leave DMA in flight: those pages
     * stay reserved and are never returned to the process pool. */
    if (!gpu.quarantined) (void)pages_free(memory, ADRENO_ARENA_SIZE / PAGE_SIZE);
}

bool redmi2_adreno_resting(void) { return !on; }

bool adreno_available(void) { return available && !gpu.quarantined; }

/* Linux's adreno_device.c: chip 3.0.6.0, given to user space as a 307 since
 * the A305C is a 306; Mesa's freedreno takes it as one. */
void adreno_info(struct adreno_info *info) {
    *info = (struct adreno_info){.gpu_id = 307,
                                 .chip_id = 0x03000600,
                                 .max_frequency = 200000000,
                                 .gmem_bytes = ADRENO_GMEM_BYTES};
}

/* Waking may restore the context banks' secure configuration. */
enum adreno_start adreno_power_on(uint32_t *ring, uint32_t ttbr0, uint32_t *wptr) {
    if (!adreno_available() || on) return ADRENO_START_FAILED;
    if (qcom_scm_busy()) return ADRENO_START_BUSY;
    /* A wake that fails part way cannot be tried again: pages draw on the
     * CPU from then on. */
    if (!adreno_wake(&gpu, ring, ttbr0)) {
        available = false;
        return ADRENO_START_FAILED;
    }
    on = true;
    table_failed = false;
    *wptr = gpu.ring_write;
    return ADRENO_STARTED;
}

/* An idle GPU slumbers; one that is not (a job hung or erred) is halted
 * first. */
void adreno_power_off(void) {
    if (!on) return;
    on = false;
    if (!adreno_slumber(&gpu)) adreno_power_down(&gpu);
}

void adreno_table(uint32_t ttbr0) {
    if (on && !adreno_use_table(&gpu, ttbr0)) table_failed = true;
}

void adreno_tlb_flush(void) {
    if (on && !adreno_tlb_empty(&gpu)) table_failed = true;
}

void adreno_kick(uint32_t wptr) {
    if (on && !table_failed) adreno_ring_kick(&gpu, wptr);
}

/* A table that did not take reads as an error, which resets the GPU. */
void adreno_progress(struct adreno_progress *p) {
    *p = (struct adreno_progress){0};
    if (!on) return;
    adreno_read_progress(&gpu, p);
    if (table_failed) p->fault |= 1;
}

enum adreno_wipe adreno_gmem_wipe(uint32_t *wptr) {
    if (!on) return ADRENO_WIPE_FAILED;
    adreno_gmem_wipe_ring(&gpu, wptr);
    return ADRENO_WIPED;
}
