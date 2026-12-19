/* SPDX-License-Identifier: GPL-2.0-only
 * The Nexus 5's Adreno 330 (MSM8974 v2): its power, clocks, SMMU and command
 * processor. Sequences and values: Google's hammerhead kernel (KGSL's
 * adreno_a3xx.c, adreno_ringbuffer.c, kgsl_iommu.c; msm_iommu-v1.c,
 * msm8974-v2-iommu.dtsi) and Linux's a3xx_gpu.c, mmcc-msm8974.c and
 * clk-smd-rpm.c. */
#include "adreno.h"
#include "nexus5.h"
#include "platform.h"
#include "qcom_scm.h"
#include "runtime_files.h"
#include "wire.h"
#include <string.h>

#define MMCC         0xfd8c0000u
#define GPU          0xfdb00000u
#define SMMU         0xfdb10000u
#define CB0          (SMMU + 0x8000u)
#define OCMEM        0xfdd00000u
#define OCMEM_DM     0xfdd02000u
#define OCMEM_MEMORY 0xfec00000u

/* MMCC: the MMPLL1 vote and status, the GPU's two power domains (GX, the
 * core; CX, its bus side and SMMU), the clocks KGSL runs it on and OCMEM's
 * interface clock. */
enum {
    MMPLL1_VOTE = 0x0100,
    MMPLL1_STATUS = 0x005c,
    GX_GDSC = 0x4024,
    CX_GDSC = 0x4034,
    GFX3D_CBCR = 0x4028,
    AXI_CBCR = 0x4038,
    AHB_CBCR = 0x403c,
    OCMEMNOC_CBCR = 0x4058,
};

static uint32_t rd(uintptr_t a) { return mmio_read32(a); }

static void wr(uintptr_t a, uint32_t v) { mmio_write32(a, v); }

static void bits(uintptr_t a, uint32_t mask, uint32_t value) { wr(a, (rd(a) & ~mask) | value); }

static void reg(unsigned r, uint32_t v) { wr(GPU + 4 * r, v); }

static uint32_t greg(unsigned r) { return rd(GPU + 4 * r); }

/* ---- power ---- */

/* gdsc.c's enable: the waits Linux and the vendor set (EN_REST 2, EN_FEW 8,
 * CLK_DIS 2), software control, collapse cleared, then PWR_ON. */
static bool gdsc_on(unsigned offset) {
    bits(MMCC + offset, 0x00fff007, 0x00282000);
    barrier();
    bool on = nexus5_wait_bits(MMCC + offset, 1u << 31, true, 10000);
    delay_us(2);
    return on;
}

static bool gdsc_off(unsigned offset) {
    bits(MMCC + offset, 1, 1);
    barrier();
    return nexus5_wait_bits(MMCC + offset, 1u << 31, false, 10000);
}

static bool branch_on(unsigned offset) {
    bits(MMCC + offset, 1, 1);
    barrier();
    return nexus5_wait_bits(MMCC + offset, 1u << 31, false, 10000);
}

static void branch_off(unsigned offset) {
    bits(MMCC + offset, 1, 0);
    barrier();
    (void)nexus5_wait_bits(MMCC + offset, 1u << 31, true, 10000);
}

/* At handoff the bootloader has finished drawing. On hammerhead it leaves
 * the 3D core powered even though its bus and SMMU are off. The first GPU
 * client takes both domains back through adreno_power_on. */
void nexus5_gpu_idle_handoff(void) {
    if (!(rd(MMCC + GX_GDSC) >> 31) || (rd(MMCC + CX_GDSC) >> 31)) return;
    branch_off(GFX3D_CBCR);
    if (rd(MMCC + GFX3D_CBCR) >> 31) (void)gdsc_off(GX_GDSC);
}

/* ---- the GPU for the GPU service (include/adreno.h) ---- */

/* RBBM_INT_0 errors: AHB errors, register timeouts, CP opcode and
 * reserved-bit errors (not the CP's hardware fault, as on the Redmi 2),
 * CP_PROTECT faults, the AHB error halt, hang detection and UCHE
 * out-of-bounds accesses. The micro engine's and prefetch parser's
 * master split timeouts are stalls, as on the Redmi 2 (A3XX_STALLS,
 * include/adreno.h). */
#define GPU_ERRORS 0x03210606u

/* Its tile memory: OCMEM's first megabyte. */
enum { GMEM_BYTES = 0x100000 };

/* gpu_on: its rail and clock voted, its power under way; clocked: its
 * registers reachable (domains on, clocks running), which power_down writes
 * first; table_failed: a table switch or TLB flush since it started did not
 * take, so no job may run until it is reset (as on the Redmi 2). */
static bool gpu_on, gpu_clocked, table_failed;

/* The microcode, from the boot bundle (adreno_available). */
enum { PM4_BYTES = 9220, PFP_BYTES = 2212 };

static const unsigned char *pm4, *pfp;

static void load_words(unsigned address, unsigned data, const unsigned char *code, unsigned size) {
    reg(address, 0);
    /* The first word is the version, not microcode. */
    for (unsigned i = 4; i < size; i += 4) reg(data, le32(code + i));
}

/* The SMMU's TLB emptied (TLBIALL), then synced (TLBSYNC, its status). */
static bool tlb_flush(void) {
    barrier();
    wr(CB0 + 0x618, 0);
    barrier();
    wr(CB0 + 0x7f0, 0);
    return nexus5_wait_bits(CB0 + 0x7f4, 1, false, 10000);
}

/* msm_iommu-v1.c's __program_iommu and the GPU SMMU's BFB values, then
 * context bank 0 for stream 0 (the GPU's user stream): stage 1, non-secure,
 * short descriptors on ttbr0, faults terminating the transaction. */
static bool smmu_start(uint32_t ttbr0) {
    wr(SMMU + 0x10, 0);
    wr(SMMU + 0x08, 0);
    wr(SMMU + 0x40, 0);
    wr(SMMU + 0x4c, 0);
    wr(SMMU + 0x68, 0);
    unsigned groups = rd(SMMU + 0x20) & 0xff;
    for (unsigned i = 0; i < groups && i < 128; ++i) wr(SMMU + 0x800 + 4 * i, 0);
    barrier();
    wr(SMMU + 0x00,
       (1u << 21) | (1u << 10) | (1u << 8) | (1u << 5) | (1u << 4) | (1u << 2) | (1u << 1));
    static const uint32_t bfb[][2] = {
        {0x204c, 0x3}, {0x2050, 0x0},  {0x2514, 0x4}, {0x2540, 0x10}, {0x256c, 0x0},  {0x20ac, 0x0},
        {0x215c, 0x0}, {0x220c, 0x20}, {0x2314, 0x0}, {0x2394, 0x1},  {0x2414, 0x81}, {0x2008, 0x0},
    };
    for (unsigned i = 0; i < sizeof(bfb) / sizeof(*bfb); ++i) wr(SMMU + bfb[i][0], bfb[i][1]);
    barrier();
    static const unsigned clear[] = {0x04, 0x60,  0x5c, 0x3c, 0x50, 0x38,
                                     0x00, 0x618, 0x30, 0x20, 0x28};
    for (unsigned i = 0; i < sizeof(clear) / sizeof(*clear); ++i) wr(CB0 + clear[i], 0);
    barrier();
    wr(CB0 + 0x30, 0);
    wr(CB0 + 0x20, ttbr0);
    wr(CB0 + 0x04, (1u << 28) | (1u << 29) | (1u << 30));
    wr(SMMU + 0x800, 1u << 31);
    wr(SMMU + 0xc00, (3u << 18) | (0xau << 12));
    wr(SMMU + 0x1000, (1u << 24) | (1u << 16) | (0xau << 12) | (2u << 8) | 3u);
    wr(CB0 + 0x34, 1);
    wr(CB0 + 0x00, 0x1061);
    return tlb_flush() && (rd(CB0) & 1) && rd(CB0 + 0x20) == ttbr0;
}

/* KGSL's a330v2 start: VBIF, RBBM and UCHE values, the 16 protected ranges
 * with protected mode on (ME_INIT word 14), the 32 KiB ring without a read
 * pointer shadow, the microcode, then ME_INIT and a first mark. */
static bool cp_start(uint32_t *ring, uint32_t *wptr) {
    reg(0x01f6, 1u << 28);
    reg(0x0018, 1);
    barrier();
    delay_us(10);
    reg(0x0018, 0);
    barrier();
    static const uint32_t setup[][2] = {
        {0x301c, 0x0001003f}, {0x301d, 0xa4},       {0x302a, 0x3f},       {0x3036, 0x303},
        {0x3049, 3},          {0x0088, 0xffffffff}, {0x0012, 0x10},       {0x0033, 0x10},
        {0x0020, 1},          {0x0021, 0xa6ffffff}, {0x0100, 0x30000},    {0x0050, 0x10fff},
        {0x0e82, 1},          {0x0010, 0xaaaaaaaa}, {0x002e, 0x05515455}, {0x0cc0, 0},
        {0x0080, 1},          {0x0061, 0xffffffff}, {0x0063, 0x03210f7e},
    };
    for (unsigned i = 0; i < sizeof(setup) / sizeof(*setup); ++i) reg(setup[i][0], setup[i][1]);
    reg(0x045e, 7);
    for (unsigned i = 0; i < 16; ++i) reg(0x0460 + i, a3xx_protect[i]);
    memset(ring, 0, ADRENO_RING_BYTES);
    reg(0x01c1, 0x0800020c);
    reg(0x01c0, ADRENO_RING_IOVA);
    reg(0x01fc, 0x0a000000);
    reg(0x01d5, 0x003e2008);
    reg(ADRENO_MARK_REGISTER, 0);
    load_words(0x01f8, 0x01fa, pm4, PM4_BYTES);
    load_words(0x01c9, 0x01ca, pfp, PFP_BYTES);
    reg(0x01f6, 0);
    unsigned n = 0;
    ring[n++] = adreno_type3(CP_ME_INIT, 17);
    for (unsigned i = 0; i < 17; ++i) ring[n++] = a3xx_me_init[i];
    ring[n++] = adreno_type3(CP_WAIT_FOR_IDLE, 1);
    ring[n++] = 0;
    ring[n++] = adreno_type0(ADRENO_MARK_REGISTER, 1); /* the mark, 0 */
    ring[n++] = 0;
    barrier();
    reg(0x01c5, n);
    for (uint64_t start = time_us(); time_us() - start < 100000;)
        if (greg(0x01c4) == n && !(greg(0x0030) & (1u << 31)) && !(greg(0x0064) & GPU_ERRORS)) {
            *wptr = n;
            return true;
        }
    return false;
}

/* ---- OCMEM: the GPU's tile memory (GMEM_BYTES from its start) ----
 * ocmem_core.c and ocmem_rdm.c of Google's hammerhead kernel: the RPM's
 * OCMEM clock and the NOC's interface clock; TrustZone's configuration of
 * OCMEM's protection, once; regions 0 and 1 powered through the RPM
 * ("ocmp", a key per bank, 2 on, 0 off); then the megabyte locked to the
 * GPU through TrustZone, which wipes it again when it is unlocked. The
 * data mover's fill engine zeroes it before each lock; the CPU, which can
 * read OCMEM (not write it) while it is unlocked, checks the fill. */

static bool ocmem_configured, ocmem_locked, ocmem_on;

static bool ocmem_fill(void) {
    wr(OCMEM_DM + 0x0c, 0);          /* DM_INTR_MASK */
    wr(OCMEM_DM + 0x08, 0x20003);    /* DM_INTR_CLR */
    wr(OCMEM_DM + 0x18, 0);          /* DM_CLR_OFFSET */
    wr(OCMEM_DM + 0x1c, GMEM_BYTES); /* DM_CLR_SIZE */
    wr(OCMEM_DM + 0x20, 0);          /* DM_CLR_PATTERN */
    barrier();
    wr(OCMEM_DM + 0x24, 1); /* DM_CLR_TRIGGER */
    bool done = nexus5_wait_bits(OCMEM_DM + 0x10, 2, true, 20000) && !rd(OCMEM_DM + 0x14);
    wr(OCMEM_DM + 0x08, 2);
    volatile const uint32_t *m = (volatile const uint32_t *)OCMEM_MEMORY;
    return done && !m[0] && !m[GMEM_BYTES / 8] && !m[GMEM_BYTES / 4 - 1];
}

/* Regions 0 and 1, each with its four banks on (2) or off (0). */
static bool ocmem_regions(bool on) {
    uint32_t banks[4][2];
    for (unsigned i = 0; i < 4; ++i) {
        banks[i][0] = i;
        banks[i][1] = on ? 2 : 0;
    }
    bool ok = true;
    for (unsigned r = 0; r < 2; ++r) ok = nexus5_rpm_request(FOURCC("ocmp"), r, 4, banks) && ok;
    return ok;
}

/* GMEM to the GPU (client 1), or back from it, when TrustZone wipes it. */
static bool ocmem_lock(void) {
    if (!qcom_scm_ocmem(true, 1, 0, GMEM_BYTES)) return false;
    ocmem_locked = true;
    return true;
}

static bool ocmem_unlock(void) {
    if (!ocmem_locked) return true;
    if (!qcom_scm_ocmem(false, 1, 0, GMEM_BYTES)) return false;
    ocmem_locked = false;
    return true;
}

static enum adreno_start ocmem_up(void) {
    if (qcom_scm_busy()) return ADRENO_START_BUSY;
    if (!nexus5_rpm_clock(FOURCC("clk2"), 2, 320000) || !branch_on(OCMEMNOC_CBCR) ||
        (!ocmem_configured && !qcom_scm_ocmem_restore()))
        return ADRENO_START_FAILED;
    ocmem_configured = true;
    /* A lock an earlier stop could not undo goes first: TrustZone wipes. */
    if (!ocmem_unlock()) return ADRENO_START_FAILED;
    /* On before the regions, so that a stop powers down whichever took. */
    ocmem_on = true;
    if (!ocmem_regions(true)) return ADRENO_START_FAILED;
    /* PSGSC_STATUS: macros 0-15 on; then the fill, and the lock. */
    return nexus5_wait_bits(OCMEM + 0x38, 0xffff, false, 10000) && ocmem_fill() && ocmem_lock()
               ? ADRENO_STARTED
               : ADRENO_START_FAILED;
}

static void ocmem_down(void) {
    /* With a secure call under way the lock stays, and with it the power:
     * the next start unlocks it first. */
    if (qcom_scm_busy() || !ocmem_unlock()) return;
    if (ocmem_on) (void)ocmem_regions(false);
    ocmem_on = false;
    branch_off(OCMEMNOC_CBCR);
    (void)nexus5_rpm_clock(FOURCC("clk2"), 2, 0);
}

enum adreno_wipe adreno_gmem_wipe(uint32_t *wptr) {
    (void)wptr;
    if (qcom_scm_busy()) return ADRENO_WIPE_BUSY;
    return ocmem_unlock() && ocmem_fill() && ocmem_lock() ? ADRENO_WIPED : ADRENO_WIPE_FAILED;
}

static void power_down(void) {
    if (gpu_clocked) {
        reg(0x01f6, 1u << 28);
        reg(0x0018, 1);
        barrier();
    }
    gpu_clocked = false;
    branch_off(GFX3D_CBCR);
    branch_off(AXI_CBCR);
    branch_off(AHB_CBCR);
    (void)gdsc_off(CX_GDSC);
    (void)gdsc_off(GX_GDSC);
    bits(MMCC + MMPLL1_VOTE, 2, 0);
    (void)nexus5_rpm_clock(FOURCC("clk2"), 1, 0);
    (void)nexus5_rpm_corner(FOURCC("smpb"), 4, 1);
    ocmem_down();
}

enum adreno_start adreno_power_on(uint32_t *ring, uint32_t ttbr0, uint32_t *wptr) {
    if (gpu_on || !adreno_available()) return ADRENO_START_FAILED;
    if (qcom_scm_busy()) return ADRENO_START_BUSY;
    /* The GPU rail at nominal and its RPM-owned clock at KGSL's 320 MHz. */
    if (!nexus5_rpm_corner(FOURCC("smpb"), 4, 5)) return ADRENO_START_FAILED;
    if (!nexus5_rpm_clock(FOURCC("clk2"), 1, 320000)) {
        (void)nexus5_rpm_corner(FOURCC("smpb"), 4, 1);
        return ADRENO_START_FAILED;
    }
    gpu_on = true;
    table_failed = false;
    bits(MMCC + MMPLL1_VOTE, 2, 2);
    barrier();
    /* MMPLL1 locked, both power domains and the three clocks on, an A330
     * v2, OCMEM up, then the SMMU and the command processor started. */
    enum adreno_start start = ADRENO_START_FAILED;
    if (nexus5_wait_bits(MMCC + MMPLL1_STATUS, 1u << 17, true, 10000) && gdsc_on(GX_GDSC) &&
        gdsc_on(CX_GDSC) && branch_on(AHB_CBCR) && branch_on(AXI_CBCR) && branch_on(GFX3D_CBCR)) {
        gpu_clocked = true;
        if (greg(0x0000) == 0x00060010) start = ocmem_up();
        if (start == ADRENO_STARTED && !(smmu_start(ttbr0) && cp_start(ring, wptr)))
            start = ADRENO_START_FAILED;
    }
    if (start != ADRENO_STARTED) adreno_power_off();
    return start;
}

void adreno_power_off(void) {
    if (!gpu_on) return;
    power_down();
    gpu_on = false;
}

void adreno_table(uint32_t ttbr0) {
    if (!gpu_on) return;
    wr(CB0 + 0x20, ttbr0);
    if (rd(CB0 + 0x20) != ttbr0) table_failed = true;
    adreno_tlb_flush();
}

void adreno_tlb_flush(void) {
    if (!gpu_on) return;
    if (!tlb_flush()) table_failed = true;
}

void adreno_kick(uint32_t wptr) {
    if (!gpu_on || table_failed) return;
    barrier();
    reg(0x01c5, wptr);
}

void adreno_progress(struct adreno_progress *p) {
    if (!gpu_on) {
        *p = (struct adreno_progress){0};
        return;
    }
    uint32_t status = greg(0x0064) & (GPU_ERRORS | A3XX_STALLS),
             fsr = rd(CB0 + 0x58) & A3XX_SMMU_FAULTS;
    p->mark = greg(ADRENO_MARK_REGISTER);
    p->rptr = greg(0x01c4);
    p->fault = (status & GPU_ERRORS) | (fsr ? 1u << 31 : 0);
    p->stalled = (status & A3XX_STALLS) != 0;
    if (status) reg(0x0061, status);
    if (fsr) {
        wr(CB0 + 0x58, fsr);
        /* A stalled transaction would wait for a resume: terminate it. */
        wr(CB0 + 0x08, 1);
    }
    /* A table that did not take reads as an error, which resets the GPU. */
    if (table_failed) p->fault |= 1;
}

void adreno_info(struct adreno_info *info) {
    *info = (struct adreno_info){
        .gpu_id = 330, .chip_id = 0x03030001, .max_frequency = 320000000, .gmem_bytes = GMEM_BYTES};
}

/* Looked up once: the boot bundle's files never change. */
bool adreno_available(void) {
    static bool looked;
    if (!looked) {
        looked = true;
        const struct runtime_file *a = runtime_file_find("/firmware/adreno/a330_pm4.fw"),
                                  *b = runtime_file_find("/firmware/adreno/a330_pfp.fw");
        if (a && b && a->size == PM4_BYTES && b->size == PFP_BYTES) {
            pm4 = runtime_file_data(a);
            pfp = runtime_file_data(b);
        }
    }
    return pfp;
}
