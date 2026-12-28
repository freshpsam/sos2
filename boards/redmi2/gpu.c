/* SPDX-License-Identifier: GPL-2.0-only
 * Copyright (C) 2013 Red Hat; Rob Clark
 * Copyright (c) 2014 The Linux Foundation. All rights reserved.
 * The Redmi 2's Adreno 306 for the GPU service (kernel/gpu/adreno.h), which
 * runs pages' WebGL on it, as the Nexus 5's Adreno 330 (boards/nexus5/
 * gpu.c): its power, clocks, SMMU context banks, command processor and tile
 * memory (GMEM); on with the service's first job, off after it has been
 * idle. The CPU draws the screen and paints pages, both faster than the A306
 * does (docs/gpu.md). At boot the GPU starts once on its own arena; then it
 * goes off until a job wants it.
 * Hardware sequences: Linux v6.12 a3xx_gpu.c, gcc-msm8916.c, qcom_iommu.c;
 * register protection, ME_INIT and the GMEM restore: KGSL's
 * adreno_a3xx.c. See third_party/adreno and docs/gpu.md for provenance and
 * limits. */
#include "a306_gmem.h"
#include "boot/runtime_files.h"
#include "gpu/adreno.h"
#include "memory/page_alloc.h"
#include "qcom/scm.h"
#include "redmi2.h"
#include "soc.h"
#include "system/sha256.h"
#include "wire.h"

#define GCC        0x01800000u
#define GPU        0x01c00000u
#define SMMU       0x01f08000u
/* RBBM_INT_0 errors that keep the GPU from slumbering. */
#define GPU_ERRORS 0x03210f7eu
/* RBBM_INT_0 errors the GPU service's jobs report: KGSL's A3xx error
 * interrupts (adreno_a3xx.c, A3XX_INT_MASK), AHB errors, opcode and
 * reserved-bit errors, protection faults, the AHB error halt and UCHE
 * out-of-bounds accesses; as on the Nexus 5 not a type-0 packet in an IB,
 * which freedreno's are full of, the ATB overflow or the ringbuffer hardware
 * fault; not the register timeout or hang detection. The micro engine's and
 * prefetch parser's master split timeouts, which KGSL's mask leaves out,
 * latch too but as stalls: on the handset (2026-12-02) nearly every job that
 * raised one finished within 40 ms when let run (10,699 of 10,714), while
 * resetting each lost them by the thousand. And the context banks' fault
 * bits (A3XX_STALLS, A3XX_SMMU_FAULTS: kernel/gpu/adreno.h). */
#define SERVICE_ERRORS 0x02210602u

enum {
    TIMEOUT_US = 100000,
    PM4_BYTES = 9220,
    PFP_BYTES = 1156,
    RING_WORDS = ADRENO_RING_BYTES / 4,
    /* The arena, kernel-owned pages only its own table maps, holds what the
     * boot's start runs on: that table (the root, the first gigabyte's middle
     * table and the ring's leaves), a ring the command processor reads at
     * ADRENO_RING_IOVA as in the service's tables, and a read-only page of
     * zeros after it. */
    ARENA_MIDDLE = 0x1000,
    ARENA_LEAVES = 0x2000,
    ARENA_RING = 0x3000,
    ARENA_ZEROS = ARENA_RING + ADRENO_RING_BYTES,
    ARENA_SIZE = ARENA_ZEROS + 0x1000,
    /* The A306's tile memory (GMEM), as Linux's adreno_device.c has it. */
    GMEM_BYTES = 0x20000,
    GDSCR = GCC + 0x5901c, /* the OXILI power domain */
    /* The GPU's registers, by number. */
    RBBM_SW_RESET = 0x0018,
    RBBM_STATUS = 0x0030,
    RBBM_INT_CLEAR = 0x0061,
    RBBM_INT_MASK = 0x0063,
    RBBM_INT_STATUS = 0x0064,
    CP_RB_RPTR = 0x01c4,
    CP_RB_WPTR = 0x01c5,
    CP_ME_CNTL = 0x01f6,
    ME_HALT = 1 << 28,
    HLSQ_CL_CONTROL_0 = 0x2211,
};

#define GPU_BUSY (1u << 31)

static unsigned char *arena;
/* The ring the engine runs: the arena's at boot, then the service's. */
static uint32_t *ring;
static unsigned ring_write;
static const unsigned char *pm4, *pfp;
/* available: pages may use the GPU, it started at boot; on: the service has
 * it on; table_failed: a table switch or TLB flush while it was did not take,
 * so no job may run until it is reset. */
static bool available, on, table_failed;
/* powered: the OXILI power domain is on (some clocks may be off); clocked:
 * all five clocks too, so GPU registers may be touched; quarantined: the GPU
 * was powered when it failed, so it stays off and its arena is never
 * reused. */
static bool powered, clocked, quarantined;

/* The GPU's own registers, without the barriers around each: the microcode
 * alone is 2,600 words. */
static void reg(unsigned r, uint32_t v) { mmio_write32(GPU + 4 * r, v); }

static uint32_t greg(unsigned r) { return mmio_read32(GPU + 4 * r); }

/* The GPU's clocks in the vendor's slumber order (bimc_gpu, bimc_gfx, gmem,
 * ahb, gfx3d). */
static const unsigned branches[] = {0x31040, 0x31024, 0x59024, 0x59028, 0x59020};

static bool clock_on(unsigned offset) { return redmi2_branch(GCC + offset, true, TIMEOUT_US); }

/* The clocks off in the vendor's order, then the power domain collapsed:
 * whether it went off. From the first clock off nothing may touch the GPU. */
static bool collapse(void) {
    clocked = false;
    for (unsigned i = 0; i < 5; ++i) (void)redmi2_branch(GCC + branches[i], false, TIMEOUT_US);
    update32(GDSCR, 1, 1);
    return wait_bits(GDSCR, 1u << 31, 0, TIMEOUT_US);
}

/* The engine halted and held in reset, so no DMA runs (only with every clock
 * running: KGSL never touches the GPU's registers otherwise), then off as at
 * slumber; a domain that will not collapse stays on. */
static bool halt(void) {
    if (clocked) {
        reg(RBBM_INT_MASK, 0);
        reg(CP_ME_CNTL, ME_HALT);
        reg(RBBM_SW_RESET, 1);
        barrier();
        (void)greg(RBBM_SW_RESET);
    }
    powered = false;
    return collapse();
}

/* A failed or faulted GPU stays off for the boot, so it costs nothing in
 * standby. */
static void disable(void) {
    available = false;
    if (!powered) return;
    quarantined = true;
    (void)halt();
}

static bool clocks(void) {
    /* Do not retune a shared PLL or change voltage. GPLL0 is the existing
     * 800 MHz source; dedicated GPU roots run at a conservative 200 MHz. */
    if (!(read32(GPLL0_STATUS) & GPLL0_ACTIVE)) return false;
    update32(GCC + 0x45000, 1, 1);
    update32(GCC + 0x4500c, 1u << 12 | 1u << 2, 1u << 12 | 1u << 2);
    if (!wait_bits(GCC + 0x12038, CLOCK_OFF, 0, TIMEOUT_US) ||
        !wait_bits(GCC + 0x12020, CLOCK_OFF, 0, TIMEOUT_US))
        return false;
    /* OXILI GDSC: software control, with the waits Linux's gdsc.c and the
     * vendor's set (EN_REST 2, EN_FEW 8, CLK_DIS 2): EN_FEW paces the
     * power switches against inrush on the core rail. No clock starts
     * within 1 us of the domain's power (gdsc_enable). */
    update32(GDSCR, 0x00fff007, 0x00282000);
    /* From here a failure turns the domain and its clocks off again. */
    powered = true;
    if (!wait_bits(GDSCR, 1u << 31, 1u << 31, TIMEOUT_US)) return false;
    delay_us(2);
    write32(GCC + 0x59004, 0x307);
    update32(GCC + 0x59000, 1, 1);
    write32(GCC + 0x3102c, 0x107);
    update32(GCC + 0x31028, 1, 1);
    if (!wait_bits(GCC + 0x59000, 1, 0, TIMEOUT_US) ||
        !wait_bits(GCC + 0x31028, 1, 0, TIMEOUT_US) || !clock_on(0x59028) || !clock_on(0x31024) ||
        !clock_on(0x31040) || !clock_on(0x59024) || !clock_on(0x59020))
        return false;
    clocked = true;
    /* Never leave an inherited command queue running while replacing tables. */
    reg(CP_ME_CNTL, ME_HALT);
    reg(RBBM_SW_RESET, 1);
    barrier();
    return true;
}

/* The SMMU's two GPU context banks, outside the GPU's power domain. */
static uintptr_t bank(unsigned cb) { return SMMU + cb * 4096; }

/* Their secure configuration restored, then the table at ttbr0. */
static bool banks(uint32_t ttbr0) {
    for (unsigned cb = 1; cb <= 2; ++cb) {
        if (!qcom_scm_gpu_restore(cb)) return false;
        uintptr_t a = bank(cb);
        const uint32_t setup[][2] = {
            {0, 0},
            {0x58, A3XX_SMMU_FAULTS},
            {0x08, 1},
            {0x20, ttbr0},
            {0x24, cb << 16},
            {0x28, 0},
            {0x2c, 0},
            {0x10, 0x38002},    /* upstream SEP, 40-bit output, ARM32 LPAE */
            {0x30, 0x80802020}, /* EAE, EPD1, T0SZ=32, outer-shareable NC walk */
            {0x38, 0x44},
            {0x3c, 0},
            {0x34, cb},
            {0x610, cb},
            {0x7f0, 0},
        };
        for (unsigned i = 0; i < sizeof(setup) / sizeof(*setup); ++i)
            write32(a + setup[i][0], setup[i][1]);
        if (!wait_bits(a + 0x7f4, 1, 0, TIMEOUT_US)) return false;
        /* ASIDPNE, CFRE, AFE, TRE, M, polled: a fault terminates the
         * transaction, as Linux's qcom_iommu has it, so a page's job that
         * faults carries on, and the service still sees the fault. */
        write32(a, 0x1027);
        /* ASIDPNE reads as zero on this SMMU (seen on the phone: 0xa7 back);
         * Linux's qcom_iommu sets it the same way and never reads it back.
         * Translation, faults and the table must have taken. */
        uint32_t control = read32(a), table = read32(a + 0x20);
        if ((control & 0x27) != 0x27 || table != ttbr0) return false;
    }
    return true;
}

/* Both banks still translating as banks() left them (ASIDPNE reads as zero):
 * the power domain's collapse leaves them be. */
static bool banks_kept(void) {
    return (read32(bank(1)) & 0x27) == 0x27 && (read32(bank(2)) & 0x27) == 0x27;
}

/* The arena's table: its ring at ADRENO_RING_IOVA, as in the GPU service's
 * tables (kernel/gpu/adreno.h). The GPU reads ahead past the last word a job
 * uses, into the next page: on the Redmi 2, SMMU translation faults exactly
 * one page past a buffer read to its end (2026-11-28). So the ring has a
 * read-only page of zeros after it. */
static bool iommu(void) {
    _Static_assert(ADRENO_RING_IOVA % 0x200000 == 0, "the ring's leaves start their table");
    uint64_t *root = (uint64_t *)arena, *middle = (uint64_t *)(arena + ARENA_MIDDLE),
             *leaves = (uint64_t *)(arena + ARENA_LEAVES);
    root[0] = (uintptr_t)middle | 3;
    middle[ADRENO_RING_IOVA >> 21] = (uintptr_t)leaves | 3;
    for (unsigned at = ARENA_RING; at < ARENA_SIZE; at += 4096)
        leaves[(at - ARENA_RING) / 4096] = ((uintptr_t)arena + at) | ADRENO_LPAE_RO;
    barrier();
    return banks((uintptr_t)root);
}

static void word(uint32_t v) {
    ring[ring_write] = v;
    ring_write = (ring_write + 1) & (RING_WORDS - 1);
}

static void packet(unsigned opcode, unsigned count) { word(adreno_type3(opcode, count)); }

static void wait_for_idle(void) {
    packet(CP_WAIT_FOR_IDLE, 1);
    word(0);
}

/* One register written from the ring (a type-0 packet). */
static void state(unsigned address, uint32_t value) {
    word(adreno_type0(address, 1));
    word(value);
}

/* The engine out of reset on the ring at ADRENO_RING_IOVA, which the table
 * the banks are on maps: A306 settings, register protection, the ring from
 * its start, both microcode images and ME_INIT, then, run before anything
 * else:
 * - HLSQ_CL_CONTROL_0 zeroed as KGSL leaves it after its A3xx power-on
 *   fixup (idle, the register, idle, then once more as a constant, the form
 *   its GMEM words use). Mesa never writes it; pages' WebGL jobs passed on
 *   the handset with it zeroed so (2026-12-02).
 * - the mark register zero, where the service's marks start.
 * Protection is KGSL's for the A3xx (a3xx_protect_init's sixteen ranges, with
 * protected mode on in ME_INIT, as its a3xx_rb_init has it): the RBBM's
 * control, the CP's own registers, CP_PROTECT, VBIF and the SMMU behind
 * 0x4000 refuse writes from the ring and IBs. False: it did not run out
 * idle. */
static bool engine(void) {
    reg(RBBM_SW_RESET, 0);
    barrier();
    if (greg(0) == UINT32_MAX) return false;
    /* A306 settings, with interrupt status polled by the boot CPU. */
    static const uint32_t setup[][2] = {
        {0x3049, 3},       {0x3034, 10},      {0x3035, 10},         {0x0088, UINT32_MAX},
        {0x0012, 0x10},    {0x0033, 0x10},    {0x0020, 1},          {0x0021, 0xa6ffffff},
        {0x0100, 0x30000}, {0x0050, 0x10fff}, {0x0e82, 1},          {0x0010, 0xaaaaaaaa},
        {0x0080, 1},       {0x0063, 0},       {0x0061, UINT32_MAX}, {0x01c1, 0x0800020c},
        {0x045e, 7},
    };
    for (unsigned i = 0; i < sizeof(setup) / sizeof(*setup); ++i) reg(setup[i][0], setup[i][1]);
    for (unsigned i = 0; i < 16; ++i) reg(0x0460 + i, a3xx_protect[i]);
    ring_write = 0;
    reg(ADRENO_MARK_REGISTER, 0);
    reg(0x01c0, ADRENO_RING_IOVA);
    reg(0x01fc, 0x0a000000);
    /* Both microcode images, each but its first word, the version. */
    reg(0x01f8, 0);
    for (unsigned i = 4; i < PM4_BYTES; i += 4) reg(0x01fa, le32(pm4 + i));
    reg(0x01c9, 0);
    for (unsigned i = 4; i < PFP_BYTES; i += 4) reg(0x01ca, le32(pfp + i));
    reg(0x01d5, 0x000e0602);
    reg(CP_ME_CNTL, 0);
    packet(CP_ME_INIT, 17);
    for (unsigned i = 0; i < 17; ++i) word(a3xx_me_init[i]);
    wait_for_idle();
    state(HLSQ_CL_CONTROL_0, 0);
    wait_for_idle();
    packet(CP_SET_CONSTANT, 2);
    word((4u << 16) | (HLSQ_CL_CONTROL_0 - 0x2000));
    word(0);
    wait_for_idle();
    state(ADRENO_MARK_REGISTER, 0);
    barrier();
    reg(CP_RB_WPTR, ring_write);
    for (uint64_t start = time_us(); time_us() - start < TIMEOUT_US;) {
        if ((read32(bank(1) + 0x58) & A3XX_SMMU_FAULTS) ||
            (read32(bank(2) + 0x58) & A3XX_SMMU_FAULTS))
            return false;
        if (greg(CP_RB_RPTR) == ring_write && !(greg(RBBM_STATUS) & GPU_BUSY)) return true;
    }
    return false;
}

/* KGSL's slumber (kgsl_pwrctrl.c kgsl_pwrctrl_disable, gdsc.c gdsc_disable):
 * an idle GPU's clocks off in the vendor's order, then its power domain
 * collapsed. Its registers, microcode and caches go; the SMMU's context
 * banks, outside the domain, stay. A domain that does not report off gets
 * its power and clocks back and the GPU runs on. False if it is not idle or
 * stays on. */
static bool slumber(void) {
    /* Idle as adreno_hw_isidle has it for A3xx: the ring drained,
     * RBBM_STATUS's busy bit clear, no error pending. */
    if (greg(CP_RB_RPTR) != ring_write || (greg(RBBM_STATUS) & GPU_BUSY) ||
        (greg(RBBM_INT_STATUS) & GPU_ERRORS))
        return false;
    barrier();
    powered = false;
    if (collapse()) return true;
    update32(GDSCR, 1, 0);
    bool back = wait_bits(GDSCR, 1u << 31, 1u << 31, TIMEOUT_US);
    delay_us(2);
    for (unsigned i = 5; i-- > 0;) back &= clock_on(branches[i]);
    powered = clocked = back;
    quarantined = !back;
    return false;
}

void redmi2_adreno_init(void) {
    const struct runtime_file *a = runtime_file_find("/firmware/adreno/a300_pm4.fw"),
                              *b = runtime_file_find("/firmware/adreno/a300_pfp.fw");
    /* This is an integrity/compatibility check, not a signature verifier.
     * Firmware comes only from the trusted boot bundle, never a web process. */
    if (!a || !b || a->size != PM4_BYTES || b->size != PFP_BYTES) return;
    pm4 = runtime_file_data(a);
    pfp = runtime_file_data(b);
    if (crc32_ieee(pm4, PM4_BYTES) != 0xe68e4d55 || crc32_ieee(pfp, PFP_BYTES) != 0x0181387e ||
        !(arena = pages_alloc(ARENA_SIZE / PAGE_SIZE, 1)))
        return;
    ring = (uint32_t *)(arena + ARENA_RING);
    /* Off once it has started: the next start is the service's. */
    available = clocks() && iommu() && engine() && slumber();
    if (available) return;
    disable();
    /* Once powered, even a failed reset may leave DMA in flight: those pages
     * stay reserved and are never returned to the process pool. */
    if (!quarantined) (void)pages_free(arena, ARENA_SIZE / PAGE_SIZE);
}

bool redmi2_adreno_resting(void) { return !on; }

bool adreno_available(void) { return available && !quarantined; }

/* Linux's adreno_device.c: chip 3.0.6.0, given to user space as a 307 since
 * the A305C is a 306; Mesa's freedreno takes it as one. */
void adreno_info(struct adreno_info *info) {
    *info = (struct adreno_info){.gpu_id = 307,
                                 .chip_id = 0x03000600,
                                 .max_frequency = 200000000,
                                 .gmem_bytes = GMEM_BYTES};
}

/* The context banks' recorded faults: cleared, and whether there were any. */
static bool faults_cleared(void) {
    bool any = false;
    for (unsigned cb = 1; cb <= 2; ++cb) {
        uint32_t fsr = read32(bank(cb) + 0x58) & A3XX_SMMU_FAULTS;
        if (!fsr) continue;
        any = true;
        write32(bank(cb) + 0x58, fsr);
        write32(bank(cb) + 0x08, 1); /* RESUME: terminate, had it stalled */
    }
    return any;
}

/* Both context banks' TLBs emptied as KGSL empties them after it changes a
 * table (kgsl_iommu.c, kgsl_iommu_default_setstate): TLBIALL, then TLBSYNC
 * until TLBSTATUS is idle. Invalidating by ASID left translations of the
 * last table in use on the handset (2026-12-01). The GPU idle. */
static bool tlb_empty(void) {
    bool emptied = true;
    for (unsigned cb = 1; cb <= 2; ++cb) {
        write32(bank(cb) + 0x618, 1); /* TLBIALL */
        write32(bank(cb) + 0x7f0, 0); /* TLBSYNC */
        emptied = wait_bits(bank(cb) + 0x7f4, 1, 0, TIMEOUT_US) && emptied;
    }
    return emptied;
}

/* Both context banks on the long-descriptor table at ttbr0, each read back
 * before the flush as KGSL does: the GPU idle. */
static bool use_table(uint32_t ttbr0) {
    bool taken = true;
    for (unsigned cb = 1; cb <= 2; ++cb) {
        write32(bank(cb) + 0x20, ttbr0);
        write32(bank(cb) + 0x24, cb << 16);
        taken = read32(bank(cb) + 0x20) == ttbr0 && taken;
    }
    return tlb_empty() && taken;
}

/* As KGSL's first command after slumber (adreno.c adreno_start): power and
 * clocks, the context banks set up again if they lost their state (which may
 * restore their secure configuration), then the engine, and the errors and
 * stalls the service reads latched (only enabled bits latch). A wake that
 * fails part way cannot be tried again: pages draw on the CPU from then on. */
enum adreno_start adreno_power_on(uint32_t *service_ring, uint32_t ttbr0, uint32_t *wptr) {
    if (!adreno_available() || on) return ADRENO_START_FAILED;
    if (qcom_scm_busy()) return ADRENO_START_BUSY;
    ring = service_ring;
    bool ready = clocks() && (banks_kept() ? use_table(ttbr0) : banks(ttbr0));
    if (ready) (void)faults_cleared();
    if (!ready || !engine()) {
        disable();
        return ADRENO_START_FAILED;
    }
    reg(RBBM_INT_CLEAR, UINT32_MAX);
    reg(RBBM_INT_MASK, SERVICE_ERRORS | A3XX_STALLS);
    on = true;
    table_failed = false;
    *wptr = ring_write;
    return ADRENO_STARTED;
}

/* An idle GPU slumbers; one that is not (a job hung or erred) is halted
 * first, as KGSL's recovery takes it down. */
void adreno_power_off(void) {
    if (!on) return;
    on = false;
    if (!slumber() && powered) quarantined = !halt();
}

void adreno_table(uint32_t ttbr0) {
    if (on && !use_table(ttbr0)) table_failed = true;
}

void adreno_tlb_flush(void) {
    if (on && !tlb_empty()) table_failed = true;
}

void adreno_kick(uint32_t wptr) {
    if (!on || table_failed) return;
    ring_write = wptr;
    barrier();
    reg(CP_RB_WPTR, wptr);
}

/* The jobs' last mark, the ring's read pointer, and CP errors or (bit 31)
 * SMMU faults, and stalls, since the last look, which are cleared. A table
 * that did not take reads as an error, which resets the GPU. */
void adreno_progress(struct adreno_progress *p) {
    *p = (struct adreno_progress){0};
    if (!on) return;
    uint32_t status = greg(RBBM_INT_STATUS) & (SERVICE_ERRORS | A3XX_STALLS);
    bool faulted = faults_cleared();
    p->mark = greg(ADRENO_MARK_REGISTER);
    p->rptr = greg(CP_RB_RPTR);
    p->fault = (status & SERVICE_ERRORS) | (faulted ? 1u << 31 : 0) | table_failed;
    p->stalled = (status & A3XX_STALLS) != 0;
    if (status) reg(RBBM_INT_CLEAR, status);
}

/* GMEM, which pages draw through and another page's jobs must find zeroed:
 * KGSL's restore (a306_gmem.h) fills it from a texture, here the zeros every
 * service table maps. Its vertices go on the ring first, as a NOP's payload
 * the GPU reads at the ring's address. */
enum adreno_wipe adreno_gmem_wipe(uint32_t *wptr) {
    enum { WIPE_WORDS = 320 }; /* the most it takes, its payload included */

    _Static_assert(A306_GMEM_WIDTH * A306_GMEM_HEIGHT * 4 == GMEM_BYTES &&
                       GMEM_BYTES + 4096 <= ADRENO_ZERO_BYTES,
                   "GMEM's surface");
    if (!on) return ADRENO_WIPE_FAILED;
    ring_write = *wptr;
    /* No packet straddles the ring's end: the words up to it become one-word
     * type-2 NOPs first. The jobs before have run, so this cannot overwrite
     * live commands. */
    if (ring_write > RING_WORDS - WIPE_WORDS)
        while (ring_write) word(0x80000000);
    /* What a page's tile passes leave and KGSL's words do not set, which
     * freedreno sets for each tile (fd3_gmem.c): the bin's offset, binning's
     * visibility stream off, and the frame's size, here GMEM's surface. */
    state(0x210e, 0);                                        /* RB_WINDOW_OFFSET */
    state(0x21e4, 0);                                        /* PC_VSTREAM_CONTROL */
    state(0x0ce0, A306_GMEM_WIDTH | A306_GMEM_HEIGHT << 14); /* RB_FRAME_BUFFER_DIMENSION */
    packet(CP_NOP, 14);
    uint32_t vertices = ADRENO_RING_IOVA + 4 * ring_write;
    for (unsigned i = 0; i < 14; ++i) word(gmem_restore_vertices[i]);
    for (unsigned i = 0; i < sizeof(gmem_restore_words) / 4; ++i)
        word(i == GMEM_RESTORE_TEXTURE     ? ADRENO_ZERO_IOVA
             : i == GMEM_RESTORE_VERTICES  ? vertices
             : i == GMEM_RESTORE_POSITIONS ? vertices + 16
                                           : gmem_restore_words[i]);
    wait_for_idle();
    *wptr = ring_write;
    return ADRENO_WIPED;
}
