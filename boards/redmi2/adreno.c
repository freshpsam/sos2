/* SPDX-License-Identifier: GPL-2.0-only
 * Copyright (C) 2013 Red Hat; Rob Clark
 * Copyright (c) 2014 The Linux Foundation. All rights reserved.
 * MSM8916 / Adreno 306: power, clocks, SMMU context banks and command
 * processor for the GPU service's jobs (gpu.c), and the boot's self test of
 * its tile memory.
 * Hardware sequences: Linux v6.12 a3xx_gpu.c, gcc-msm8916.c, qcom_iommu.c;
 * register protection, ME_INIT and GMEM save and restore: KGSL's
 * adreno_a3xx.c. See adreno-notices.txt and docs/gpu.md for provenance and
 * limits. */
#include "a306.h"
#include "a306_gmem.h"
#include "adreno.h"
#include "platform.h"
#include "sha256.h"
#include "wire.h"

#define GCC        0x01800000u
#define GPU        0x01c00000u
#define SMMU       0x01f08000u
/* RBBM_INT_0 errors that keep the GPU from slumbering. */
#define GPU_ERRORS 0x03210f7eu
#define TIMEOUT_US 100000u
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
 * bits (A3XX_STALLS, A3XX_SMMU_FAULTS: include/adreno.h). */
#define SERVICE_ERRORS 0x02210602u

static uint32_t read32(struct adreno_device *g, uintptr_t a) {
    return g->io.read(g->io.context, a);
}

static void write32(struct adreno_device *g, uintptr_t a, uint32_t v) {
    g->io.write(g->io.context, a, v);
}

static void sync(struct adreno_device *g) { g->io.barrier(g->io.context); }

static uint64_t now(struct adreno_device *g) { return g->io.now(g->io.context); }

static void reg(struct adreno_device *g, unsigned r, uint32_t v) { write32(g, GPU + 4 * r, v); }

static void bits(struct adreno_device *g, uintptr_t a, uint32_t mask, uint32_t value) {
    write32(g, a, (read32(g, a) & ~mask) | value);
}

static bool wait_bits(struct adreno_device *g, uintptr_t a, uint32_t mask, uint32_t value) {
    uint64_t start = now(g);
    for (unsigned i = 0; i < 1000000; ++i) {
        if ((read32(g, a) & mask) == value) return true;
        if (now(g) - start >= TIMEOUT_US) break;
    }
    return false;
}

bool adreno_firmware_valid(const void *pm4, unsigned n, const void *pfp, unsigned m) {
    /* This is an integrity/compatibility check, not a signature verifier.
     * Firmware comes only from the trusted boot bundle, never a web process. */
    return pm4 && pfp && n == 9220 && m == 1156 && crc32_ieee(pm4, n) == 0xe68e4d55 &&
           crc32_ieee(pfp, m) == 0x0181387e;
}

/* The GPU's clocks in the vendor's slumber order (bimc_gpu, bimc_gfx, gmem,
 * ahb, gfx3d). */
static const unsigned branches[] = {0x31040, 0x31024, 0x59024, 0x59028, 0x59020};

static bool clock_branch(struct adreno_device *g, unsigned offset) {
    bits(g, GCC + offset, 1, 1);
    return wait_bits(g, GCC + offset, 1u << 31, 0);
}

/* The engine halted and held in reset, so no DMA runs (only with every clock
 * running: KGSL never touches the GPU's registers otherwise). */
static void halt(struct adreno_device *g) {
    if (!g->clocked) return;
    reg(g, 0x0063, 0);
    reg(g, 0x01f6, 1u << 28); /* interrupts off; ME halt */
    reg(g, 0x0018, 1);
    sync(g);
    (void)read32(g, GPU + 4 * 0x0018);
}

/* The clocks off in the vendor's order, then the power domain collapsed:
 * whether it went off. From the first clock off nothing may touch the GPU. */
static bool collapse(struct adreno_device *g) {
    g->clocked = false;
    g->running = false;
    g->pending = false;
    for (unsigned i = 0; i < 5; ++i) {
        bits(g, GCC + branches[i], 1, 0);
        (void)wait_bits(g, GCC + branches[i], 1u << 31, 1u << 31);
    }
    bits(g, GCC + 0x5901c, 1, 1);
    return wait_bits(g, GCC + 0x5901c, 1u << 31, 0);
}

/* A failed or faulted GPU stays off for the boot: halted, then collapsed as
 * at slumber, so it costs nothing in standby. A domain that will not
 * collapse stays on. */
void adreno_disable(struct adreno_device *g) {
    if (!g) return;
    halt(g);
    g->collapsed = false;
    if (g->powered) {
        g->powered = false;
        g->quarantined = true;
        (void)collapse(g);
    }
    g->clocked = g->running = g->pending = false;
}

static bool fail(struct adreno_device *g) {
    adreno_disable(g);
    return false;
}

static bool clocks(struct adreno_device *g) {
    /* Do not retune a shared PLL or change voltage. GPLL0 is the existing
     * 800 MHz source; dedicated GPU roots run at a conservative 200 MHz. */
    if (!(read32(g, GCC + 0x2101c) & (1u << 17))) return fail(g);
    bits(g, GCC + 0x45000, 1, 1);
    bits(g, GCC + 0x4500c, (1u << 12) | (1u << 2), (1u << 12) | (1u << 2));
    if (!wait_bits(g, GCC + 0x12038, 1u << 31, 0) || !wait_bits(g, GCC + 0x12020, 1u << 31, 0))
        return fail(g);
    /* OXILI GDSC: software control, with the waits Linux's gdsc.c and the
     * vendor's set (EN_REST 2, EN_FEW 8, CLK_DIS 2): EN_FEW paces the
     * power switches against inrush on the core rail. No clock starts
     * within 1 us of the domain's power (gdsc_enable). */
    bits(g, GCC + 0x5901c, 0x00fff007, 0x00282000);
    /* From here a failure turns the domain and its clocks off again. */
    g->powered = true;
    if (!wait_bits(g, GCC + 0x5901c, 1u << 31, 1u << 31)) return fail(g);
    uint64_t settle = now(g);
    for (unsigned i = 0; i < 1000 && now(g) - settle < 2; ++i) { }
    write32(g, GCC + 0x59004, 0x307);
    bits(g, GCC + 0x59000, 1, 1);
    write32(g, GCC + 0x3102c, 0x107);
    bits(g, GCC + 0x31028, 1, 1);
    if (!wait_bits(g, GCC + 0x59000, 1, 0) || !wait_bits(g, GCC + 0x31028, 1, 0)) return fail(g);
    if (!clock_branch(g, 0x59028) || !clock_branch(g, 0x31024) || !clock_branch(g, 0x31040) ||
        !clock_branch(g, 0x59024) || !clock_branch(g, 0x59020))
        return fail(g);
    g->clocked = true;
    /* Never leave an inherited command queue running while replacing tables. */
    reg(g, 0x01f6, 1u << 28);
    reg(g, 0x0018, 1);
    sync(g);
    return true;
}

static bool map(struct adreno_device *g, unsigned offset, unsigned size, bool writable) {
    if ((offset & 4095) || (size & 4095) || !size || offset > ADRENO_ARENA_SIZE - size)
        return false;
    uint64_t *leaves = (uint64_t *)(g->memory + ADRENO_ARENA_TABLE);
    for (unsigned i = offset / 4096; i < (offset + size) / 4096; ++i) {
        if (leaves[i]) return false;
        /* GPU user and privileged context banks share only this allowlist. */
        leaves[i] =
            ((uintptr_t)g->memory + i * 4096u) | (writable ? ADRENO_LPAE_RW : ADRENO_LPAE_RO);
    }
    return true;
}

static bool banks(struct adreno_device *g, uint32_t ttbr0);

/* The arena's table: its fence and buffers at ADRENO_IOVA plus their
 * offsets, and its ring at ADRENO_RING_IOVA, as in the GPU service's tables
 * (include/adreno.h). The GPU reads ahead past the last word a job uses,
 * into the next page: on the Redmi 2, SMMU translation faults exactly one
 * page past a buffer read to its end (2026-11-28). So every buffer has a
 * read-only page after it: the ring the spare page of zeros, the fence too,
 * the pattern a page of its own, the save its own. */
static bool iommu(struct adreno_device *g) {
    uint64_t *root = (uint64_t *)g->memory, *middle = (uint64_t *)(g->memory + 0x1000);
    root[0] = (uintptr_t)middle | 3;
    _Static_assert(
        ADRENO_ARENA_SIZE <= 0x200000 && !(ADRENO_IOVA & 0x1fffff) &&
            ADRENO_RING_IOVA % 0x200000 == 0 && ADRENO_RING_IOVA + 0x200000 <= ADRENO_IOVA &&
            ADRENO_RING_BYTES == ADRENO_RING_WORDS * 4 &&
            ADRENO_RING + ADRENO_RING_BYTES == ADRENO_FENCE &&
            ADRENO_FENCE + 4096 == ADRENO_SPARE && ADRENO_SPARE + 4096 == ADRENO_PATTERN &&
            ADRENO_PATTERN + ADRENO_GMEM_BYTES + 4096 == ADRENO_SAVE &&
            ADRENO_SAVE + ADRENO_GMEM_BYTES + 4096 == ADRENO_ARENA_SIZE,
        "the arena's layout");
    middle[ADRENO_IOVA >> 21] = (uintptr_t)(g->memory + ADRENO_ARENA_TABLE) | 3;
    if (!map(g, ADRENO_FENCE, 4096, true) || !map(g, ADRENO_SPARE, 4096, false) ||
        !map(g, ADRENO_PATTERN, ADRENO_GMEM_BYTES + 4096, false) ||
        !map(g, ADRENO_SAVE, ADRENO_GMEM_BYTES, true) ||
        !map(g, ADRENO_SAVE + ADRENO_GMEM_BYTES, 4096, false))
        return fail(g);
    uint64_t *ring = (uint64_t *)(g->memory + ADRENO_RING_TABLE);
    middle[ADRENO_RING_IOVA >> 21] = (uintptr_t)ring | 3;
    for (unsigned i = 0; i < ADRENO_RING_BYTES / 4096; ++i)
        ring[i] = ((uintptr_t)g->memory + ADRENO_RING + i * 4096u) | ADRENO_LPAE_RO;
    ring[ADRENO_RING_BYTES / 4096] = ((uintptr_t)g->memory + ADRENO_SPARE) | ADRENO_LPAE_RO;
    sync(g);
    return banks(g, (uintptr_t)root);
}

/* The SMMU's two GPU context banks, outside the GPU's power domain: their
 * secure configuration restored, then the table at ttbr0. */
static bool banks(struct adreno_device *g, uint32_t ttbr0) {
    for (unsigned cb = 1; cb <= 2; ++cb) {
        if (!g->io.restore(g->io.context, cb)) return fail(g);
        uintptr_t a = SMMU + cb * 4096;
        write32(g, a, 0);
        write32(g, a + 0x58, A3XX_SMMU_FAULTS);
        write32(g, a + 0x08, 1);
        write32(g, a + 0x20, ttbr0);
        write32(g, a + 0x24, cb << 16);
        write32(g, a + 0x28, 0);
        write32(g, a + 0x2c, 0);
        write32(g, a + 0x10, 0x38002);    /* upstream SEP, 40-bit output, ARM32 LPAE */
        write32(g, a + 0x30, 0x80802020); /* EAE, EPD1, T0SZ=32, outer-shareable NC walk */
        write32(g, a + 0x38, 0x44);
        write32(g, a + 0x3c, 0);
        write32(g, a + 0x34, cb);
        write32(g, a + 0x610, cb);
        write32(g, a + 0x7f0, 0);
        if (!wait_bits(g, a + 0x7f4, 1, 0)) return fail(g);
        /* ASIDPNE, CFRE, AFE, TRE, M, polled: a fault terminates the
         * transaction, as Linux's qcom_iommu has it, so a page's job that
         * faults carries on, and the service still sees the fault. */
        write32(g, a, 0x1027);
        sync(g);
        /* ASIDPNE reads as zero on this SMMU (seen on the phone: 0xa7 back);
         * Linux's qcom_iommu sets it the same way and never reads it back.
         * Translation, faults and the table must have taken. */
        uint32_t control = read32(g, a), table = read32(g, a + 0x20);
        if ((control & 0x27) != 0x27 || table != ttbr0) return fail(g);
    }
    return true;
}

/* Both banks still translating as banks() left them (ASIDPNE reads as zero):
 * the power domain's collapse leaves them be. */
static bool banks_kept(struct adreno_device *g) {
    for (unsigned cb = 1; cb <= 2; ++cb)
        if ((read32(g, SMMU + cb * 4096) & 0x27) != 0x27) return false;
    return true;
}

static void word(struct adreno_device *g, uint32_t v) {
    g->ring[g->ring_write] = v;
    g->ring_write = (g->ring_write + 1) & (ADRENO_RING_WORDS - 1);
}

static void packet(struct adreno_device *g, unsigned opcode, unsigned count) {
    word(g, adreno_type3(opcode, count));
}

/* One register written from the ring (a type-0 packet). */
static void state(struct adreno_device *g, unsigned address, uint32_t value) {
    word(g, adreno_type0(address, 1));
    word(g, value);
}

/* No packet straddles the ring's end: the words up to it become one-word
 * type-2 NOPs first. The jobs before have run, so this cannot overwrite live
 * commands. */
static void reserve(struct adreno_device *g, unsigned words) {
    if (g->ring_write > ADRENO_RING_WORDS - words)
        while (g->ring_write) word(g, 0x80000000);
}

/* The boot's tests: the packets since the last fence, then the GPU idle and
 * its caches flushed, then a timestamp in the arena (CACHE_FLUSH_TS). KGSL
 * ends every A3xx submission with a dummy CP_SET_CONSTANT "to trigger
 * context rollover" (adreno_ringbuffer_addcmds), so one follows. */
static void fence(struct adreno_device *g) {
    packet(g, CP_EVENT_WRITE, 1);
    word(g, HLSQ_FLUSH);
    packet(g, CP_WAIT_FOR_IDLE, 1);
    word(g, 0);
    packet(g, CP_EVENT_WRITE, 3);
    word(g, CACHE_FLUSH_TS);
    word(g, ADRENO_IOVA + ADRENO_FENCE);
    word(g, ++g->sequence);
    packet(g, CP_SET_CONSTANT, 2);
    word(g, (4u << 16) | (0x2215 - 0x2000)); /* HLSQ_CL_KERNEL_GROUP_X */
    word(g, 0);
    sync(g);
    g->pending = true;
    g->polls = 0;
    g->deadline = now(g) + TIMEOUT_US;
    reg(g, 0x01c5, g->ring_write);
}

/* 1: the fenced packets ran; 0: still running; -1: a fault, a CP error or
 * the timeout, the engine left as it stopped. */
static int job_status(struct adreno_device *g) {
    if (!g->pending) return 1;
    if ((read32(g, GPU + 4 * 0x0064) & SERVICE_ERRORS) ||
        (read32(g, SMMU + 0x1058) & A3XX_SMMU_FAULTS) ||
        (read32(g, SMMU + 0x2058) & A3XX_SMMU_FAULTS))
        return -1;
    sync(g);
    volatile uint32_t *done = (volatile uint32_t *)(g->memory + ADRENO_FENCE);
    if (*done == g->sequence && read32(g, GPU + 4 * 0x01c4) == g->ring_write &&
        !(read32(g, GPU + 4 * 0x0030) & (1u << 31))) {
        sync(g);
        g->pending = false;
        return 1;
    }
    return now(g) >= g->deadline || ++g->polls >= 1000000 ? -1 : 0;
}

static bool run(struct adreno_device *g) {
    fence(g);
    int status;
    while (!(status = job_status(g))) { }
    return status > 0;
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
 * idle (disabled). */
static bool engine(struct adreno_device *g) {
    reg(g, 0x0018, 0);
    sync(g);
    uint32_t version = read32(g, GPU);
    if (version == UINT32_MAX) return fail(g);
    /* A306 settings, with interrupt status polled by the boot CPU. */
    static const uint32_t setup[][2] = {
        {0x3049, 3},       {0x3034, 10},      {0x3035, 10},         {0x0088, UINT32_MAX},
        {0x0012, 0x10},    {0x0033, 0x10},    {0x0020, 1},          {0x0021, 0xa6ffffff},
        {0x0100, 0x30000}, {0x0050, 0x10fff}, {0x0e82, 1},          {0x0010, 0xaaaaaaaa},
        {0x0080, 1},       {0x0063, 0},       {0x0061, UINT32_MAX}, {0x01c1, 0x0800020c},
        {0x045e, 7},
    };
    for (unsigned i = 0; i < sizeof(setup) / sizeof(*setup); ++i) reg(g, setup[i][0], setup[i][1]);
    for (unsigned i = 0; i < 16; ++i) reg(g, 0x0460 + i, a3xx_protect[i]);
    g->ring_write = 0;
    g->pending = false;
    reg(g, ADRENO_MARK_REGISTER, 0);
    reg(g, 0x01c0, ADRENO_RING_IOVA);
    reg(g, 0x01fc, 0x0a000000);
    /* Both microcode images, each but its first word, the version. */
    reg(g, 0x01f8, 0);
    for (unsigned i = 4; i < g->pm4_size; i += 4) reg(g, 0x01fa, le32(g->pm4 + i));
    reg(g, 0x01c9, 0);
    for (unsigned i = 4; i < g->pfp_size; i += 4) reg(g, 0x01ca, le32(g->pfp + i));
    reg(g, 0x01d5, 0x000e0602);
    reg(g, 0x01f6, 0);
    packet(g, CP_ME_INIT, 17);
    for (unsigned i = 0; i < 17; ++i) word(g, a3xx_me_init[i]);
    packet(g, CP_WAIT_FOR_IDLE, 1);
    word(g, 0);
    state(g, 0x2211, 0); /* HLSQ_CL_CONTROL_0_REG */
    packet(g, CP_WAIT_FOR_IDLE, 1);
    word(g, 0);
    packet(g, CP_SET_CONSTANT, 2);
    word(g, (4u << 16) | (0x2211 - 0x2000));
    word(g, 0);
    packet(g, CP_WAIT_FOR_IDLE, 1);
    word(g, 0);
    state(g, ADRENO_MARK_REGISTER, 0);
    sync(g);
    reg(g, 0x01c5, g->ring_write);
    for (uint64_t start = now(g); now(g) - start < TIMEOUT_US;) {
        if ((read32(g, SMMU + 0x1058) & A3XX_SMMU_FAULTS) ||
            (read32(g, SMMU + 0x2058) & A3XX_SMMU_FAULTS))
            break;
        if (read32(g, GPU + 4 * 0x01c4) == g->ring_write &&
            !(read32(g, GPU + 4 * 0x0030) & (1u << 31))) {
            g->running = true;
            return true;
        }
    }
    return fail(g);
}

bool adreno_init(struct adreno_device *g, const struct adreno_io *io, void *arena, const void *pm4,
                 unsigned n, const void *pfp, unsigned m) {
    if (!g || g->attempted) return false;
    g->attempted = true;
    if (!io || !io->read || !io->write || !io->now || !io->barrier || !io->restore || !arena ||
        ((uintptr_t)arena & 4095) || (uintptr_t)arena > UINT32_MAX - ADRENO_ARENA_SIZE ||
        !adreno_firmware_valid(pm4, n, pfp, m))
        return false;
    g->io = *io;
    g->memory = arena;
    g->ring = (uint32_t *)(g->memory + ADRENO_RING);
    g->pm4 = pm4;
    g->pm4_size = n;
    g->pfp = pfp;
    g->pfp_size = m;
    memset(arena, 0, ADRENO_ARENA_SIZE);
    return clocks(g) && iommu(g) && engine(g);
}

/* KGSL's slumber (kgsl_pwrctrl.c kgsl_pwrctrl_disable, gdsc.c gdsc_disable):
 * an idle GPU's clocks off in the vendor's order, then its power domain
 * collapsed. Its registers, microcode and caches go; the SMMU's context
 * banks, outside the domain, stay. A domain that does not report off gets
 * its power and clocks back and the GPU runs on. */
bool adreno_slumber(struct adreno_device *g) {
    if (!g || !g->powered || !g->running || g->pending || g->quarantined) return false;
    /* Idle as adreno_hw_isidle has it for A3xx: the ring drained,
     * RBBM_STATUS's busy bit clear, no error pending. */
    if (read32(g, GPU + 4 * 0x01c4) != g->ring_write ||
        (read32(g, GPU + 4 * 0x0030) & (1u << 31)) || (read32(g, GPU + 4 * 0x0064) & GPU_ERRORS))
        return false;
    sync(g);
    g->powered = false;
    if (!collapse(g)) {
        bits(g, GCC + 0x5901c, 1, 0);
        bool back = wait_bits(g, GCC + 0x5901c, 1u << 31, 1u << 31);
        uint64_t settle = now(g);
        for (unsigned i = 0; i < 1000 && now(g) - settle < 2; ++i) { }
        for (unsigned i = 5; i-- > 0;) back &= clock_branch(g, branches[i]);
        if (back) {
            g->powered = true;
            g->clocked = true;
            g->running = true;
        } else g->quarantined = true;
        return false;
    }
    g->collapsed = true;
    return true;
}

void adreno_power_down(struct adreno_device *g) {
    if (!g || !g->powered || g->quarantined) return;
    halt(g);
    g->powered = false;
    if (collapse(g)) g->collapsed = true;
    else g->quarantined = true;
}

/* The context banks' recorded faults: cleared, and whether there were any. */
static bool faults_cleared(struct adreno_device *g) {
    bool any = false;
    for (unsigned cb = 1; cb <= 2; ++cb) {
        uintptr_t a = SMMU + cb * 4096;
        uint32_t fsr = read32(g, a + 0x58) & A3XX_SMMU_FAULTS;
        if (!fsr) continue;
        any = true;
        write32(g, a + 0x58, fsr);
        write32(g, a + 0x08, 1); /* RESUME: terminate, had it stalled */
    }
    return any;
}

/* As KGSL's first command after slumber (adreno.c adreno_start): power and
 * clocks, the context banks set up again if they lost their state, then the
 * engine, and the errors and stalls the service reads latched (only enabled
 * bits latch). */
bool adreno_wake(struct adreno_device *g, uint32_t *ring, uint32_t ttbr0) {
    if (!g || !g->collapsed || g->quarantined || !ring) return false;
    g->collapsed = false;
    g->ring = ring;
    if (!clocks(g)) return false;
    if (banks_kept(g) ? !adreno_use_table(g, ttbr0) : !banks(g, ttbr0)) return fail(g);
    (void)faults_cleared(g);
    if (!engine(g)) return false;
    reg(g, 0x0061, UINT32_MAX);
    reg(g, 0x0063, SERVICE_ERRORS | A3XX_STALLS);
    return true;
}

/* Both context banks' TLBs emptied as KGSL empties them after it changes a
 * table (kgsl_iommu.c, kgsl_iommu_default_setstate): TLBIALL, then TLBSYNC
 * until TLBSTATUS is idle. Invalidating by ASID left translations of the
 * last table in use on the handset (2026-12-01). The GPU idle. */
bool adreno_tlb_empty(struct adreno_device *g) {
    sync(g);
    bool emptied = true;
    for (unsigned cb = 1; cb <= 2; ++cb) {
        uintptr_t a = SMMU + cb * 4096;
        write32(g, a + 0x618, 1); /* TLBIALL */
        sync(g);
        write32(g, a + 0x7f0, 0); /* TLBSYNC */
        emptied = wait_bits(g, a + 0x7f4, 1, 0) && emptied;
    }
    return emptied;
}

/* Both context banks on the long-descriptor table at ttbr0, each read back
 * before the flush as KGSL does: the GPU idle. */
bool adreno_use_table(struct adreno_device *g, uint32_t ttbr0) {
    bool taken = true;
    for (unsigned cb = 1; cb <= 2; ++cb) {
        write32(g, SMMU + cb * 4096 + 0x20, ttbr0);
        write32(g, SMMU + cb * 4096 + 0x24, cb << 16);
        taken = read32(g, SMMU + cb * 4096 + 0x20) == ttbr0 && taken;
    }
    return adreno_tlb_empty(g) && taken;
}

/* The jobs' last mark, the ring's read pointer, and CP errors or (bit 31)
 * SMMU faults, and stalls, since the last look, which are cleared. */
void adreno_read_progress(struct adreno_device *g, struct adreno_progress *p) {
    uint32_t status = read32(g, GPU + 4 * 0x0064) & (SERVICE_ERRORS | A3XX_STALLS);
    bool faulted = faults_cleared(g);
    p->mark = read32(g, GPU + 4 * ADRENO_MARK_REGISTER);
    p->rptr = read32(g, GPU + 4 * 0x01c4);
    p->fault = (status & SERVICE_ERRORS) | (faulted ? 1u << 31 : 0);
    p->stalled = (status & A3XX_STALLS) != 0;
    if (status) reg(g, 0x0061, status);
}

void adreno_ring_kick(struct adreno_device *g, uint32_t wptr) {
    g->ring_write = wptr;
    sync(g);
    reg(g, 0x01c5, wptr);
}

/* ---- GMEM ----
 * The A306's 128 KiB of tile memory, which pages draw through and another
 * page's jobs must find zeroed. KGSL's restore (a306_gmem.h) fills it from a
 * texture, its save copies it out. Their vertices go on the ring first, as a
 * NOP's payload the GPU reads at the ring's address. */
enum {
    GMEM_WORDS = A306_GMEM_WIDTH * A306_GMEM_HEIGHT,
    GMEM_RING_WORDS = 320, /* the most either takes, its payload included */
};

_Static_assert(A306_GMEM_WIDTH * A306_GMEM_HEIGHT * 4 == ADRENO_GMEM_BYTES &&
                   ADRENO_GMEM_BYTES + 4096 <= ADRENO_ZERO_BYTES,
               "GMEM's surface");

static uint32_t ring_payload(struct adreno_device *g, const uint32_t *words, unsigned count) {
    packet(g, CP_NOP, count);
    uint32_t at = ADRENO_RING_IOVA + 4 * g->ring_write;
    for (unsigned i = 0; i < count; ++i) word(g, words[i]);
    return at;
}

static void gmem_restore(struct adreno_device *g, uint32_t texture) {
    reserve(g, GMEM_RING_WORDS);
    /* What a page's tile passes leave and KGSL's words do not set, which
     * freedreno sets for each tile (fd3_gmem.c): the bin's offset, binning's
     * visibility stream off, and the frame's size, here GMEM's surface. */
    state(g, 0x210e, 0);                                        /* RB_WINDOW_OFFSET */
    state(g, 0x21e4, 0);                                        /* PC_VSTREAM_CONTROL */
    state(g, 0x0ce0, A306_GMEM_WIDTH | A306_GMEM_HEIGHT << 14); /* RB_FRAME_BUFFER_DIMENSION */
    uint32_t vertices = ring_payload(g, gmem_restore_vertices, 14);
    for (unsigned i = 0; i < sizeof(gmem_restore_words) / 4; ++i)
        word(g, i == GMEM_RESTORE_TEXTURE     ? texture
                : i == GMEM_RESTORE_VERTICES  ? vertices
                : i == GMEM_RESTORE_POSITIONS ? vertices + 16
                                              : gmem_restore_words[i]);
    packet(g, CP_WAIT_FOR_IDLE, 1);
    word(g, 0);
}

static void gmem_save(struct adreno_device *g, uint32_t destination) {
    reserve(g, GMEM_RING_WORDS);
    uint32_t vertices = ring_payload(g, gmem_save_vertices, 12);
    for (unsigned i = 0; i < sizeof(gmem_save_words) / 4; ++i)
        word(g, i == GMEM_SAVE_DESTINATION ? (destination >> 5) << 4
                : i == GMEM_SAVE_VERTICES  ? vertices
                                           : gmem_save_words[i]);
}

/* Each word's four bytes vary with its place. */
static uint32_t gmem_pattern(unsigned i) {
    unsigned x = i % A306_GMEM_WIDTH, y = i / A306_GMEM_WIDTH;
    return ((x * 47 + y * 19) & 255) | (((x * 17 + y * 31) & 255) << 8) |
           (((x * 13 + y * 7) & 255) << 16) | ((i * 37 + (i >> 7)) & 255) << 24;
}

/* GMEM took a pattern, then zeros, and the save gave both back: no job
 * faulted, erred or hung, and no other words came back. */
bool adreno_gmem_selftest(struct adreno_device *g) {
    if (!g->running || g->pending) return false;
    /* The engine starts with every error masked: the test's jobs report
     * the errors the service's do. */
    reg(g, 0x0061, UINT32_MAX);
    reg(g, 0x0063, SERVICE_ERRORS);
    uint32_t *texture = (uint32_t *)(g->memory + ADRENO_PATTERN),
             *out = (uint32_t *)(g->memory + ADRENO_SAVE);
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (unsigned i = 0; i < GMEM_WORDS; ++i) texture[i] = pass ? 0 : gmem_pattern(i);
        memset(out, 0xa5, GMEM_WORDS * 4);
        gmem_restore(g, ADRENO_IOVA + ADRENO_PATTERN);
        if (!run(g)) return false;
        gmem_save(g, ADRENO_IOVA + ADRENO_SAVE);
        if (!run(g)) return false;
        for (unsigned i = 0; i < GMEM_WORDS; ++i)
            if (out[i] != (pass ? 0 : gmem_pattern(i))) return false;
    }
    return true;
}

void adreno_gmem_wipe_ring(struct adreno_device *g, uint32_t *wptr) {
    g->ring_write = *wptr;
    gmem_restore(g, ADRENO_ZERO_IOVA);
    *wptr = g->ring_write;
}
