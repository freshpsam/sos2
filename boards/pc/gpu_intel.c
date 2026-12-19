#include "intel_gpu.h"
#include "arch/cpu.h"
#include "pc.h"
#include "page_alloc.h"
#include "platform.h"
#include "vm.h"
#include <string.h>

/* Intel Gen9 (Skylake, Kaby Lake, Coffee Lake, Comet Lake) integrated GPU
 * driver for x64 PCs. Leaves UEFI's display pipes and low GGTT scanout
 * mappings untouched; reserves a 16 MiB GGTT window at the top of the GGTT
 * for the Hardware Status Page and per-context rings and LRCs, and drives
 * RCS0 in Execlists mode with 48-bit 4-level PPGTTs and coherent LLC PAT 0.
 *
 * References: Intel Gen9 Programmer's Reference Manuals (Vol 2c/2d/5/7),
 * Linux drivers/gpu/drm/i915/gt/{intel_lrc.c,intel_mocs.c,intel_sseu.c,
 * gen8_ppgtt.c} and Mesa src/intel/tools/{gfx8_context.h,intel_context.h}. */

enum {
    PCI_VENDOR_INTEL = 0x8086,
    PCI_REG_REVISION = 0x08,
    PCI_REG_MGGC = 0x50,

    /* Forcewake domains (masked: bit 16 = mask, bit 0 = enable). */
    FORCEWAKE_RENDER_GEN9 = 0x00a278,
    FORCEWAKE_ACK_RENDER_GEN9 = 0x000d84,
    FORCEWAKE_BLITTER_GEN9 = 0x00a188,
    FORCEWAKE_ACK_BLITTER_GEN9 = 0x130044,

    /* Render Command Streamer (RCS0) registers. */
    RCS0_BASE = 0x002000,
    RING_TAIL = RCS0_BASE + 0x030,
    RING_HEAD = RCS0_BASE + 0x034,
    RING_START = RCS0_BASE + 0x038,
    RING_CTL = RCS0_BASE + 0x03c,
    RING_HWS_PGA = RCS0_BASE + 0x080,
    RING_HWSTAM = RCS0_BASE + 0x098,
    RING_MI_MODE = RCS0_BASE + 0x09c,
    RING_IMR = RCS0_BASE + 0x0a8,
    RING_RESET_CTL = RCS0_BASE + 0x0d0,
    RING_ELSP = RCS0_BASE + 0x230,
    RING_EXECLIST_STATUS_LO = RCS0_BASE + 0x234,
    RING_EXECLIST_STATUS_HI = RCS0_BASE + 0x238,
    RING_CONTEXT_CONTROL = RCS0_BASE + 0x244,
    RING_MODE_GEN7 = RCS0_BASE + 0x29c,
    RING_CONTEXT_STATUS_BUF_LO = RCS0_BASE + 0x370,
    RING_CONTEXT_STATUS_PTR = RCS0_BASE + 0x3a0,

    /* Global GT registers: PAT, faults, reset, fuses, clock, MOCS, GTT flush. */
    RING_FAULT_REG = 0x004094,
    GEN8_PRIVATE_PAT_LO = 0x0040e0,
    GEN8_PRIVATE_PAT_HI = 0x0040e4,
    GEN8_FAULT_TLB_DATA0 = 0x004b10,
    GEN8_FAULT_TLB_DATA1 = 0x004b14,
    GEN8_FUSE2 = 0x009120,
    GEN8_EU_DISABLE0 = 0x009134,
    GEN6_GDRST = 0x00941c,
    CTC_MODE = 0x00a26c,
    GEN9_TIMESTAMP_OVERRIDE = 0x044074,
    GEN9_LNCFCMOCS_BASE = 0x00b020,
    GEN9_GFX_MOCS_BASE = 0x00c800,
    GFX_FLSH_CNTL_GEN6 = 0x101008,

    /* The CPU's power control MSR and its C1E enable (package-wide). */
    MSR_POWER_CTL = 0x1fc,
    POWER_CTL_C1E = 1u << 1,

    /* Control bits. */
    GEN6_GRDOM_RENDER = 1u << 1,
    STOP_RING = 1u << 8,
    MODE_IDLE = 1u << 9,
    RESET_CTL_REQUEST_RESET = 1u << 0,
    RESET_CTL_READY_TO_RESET = 1u << 1,
    GFX_RUN_LIST_ENABLE = 1u << 15,
    RING_FAULT_VALID = 1u << 0,
    GEN8_CTX_STATUS_ACTIVE_IDLE = 1u << 3,
    GEN8_CTX_STATUS_COMPLETE = 1u << 4,

    /* Execlist descriptor flags (bits 11:0). */
    GEN8_CTX_VALID = 1u << 0,
    GEN8_CTX_FORCE_PD_RESTORE = 1u << 1,
    GEN8_CTX_LEGACY_64B = 3u << 3,
    GEN8_CTX_PRIVILEGE = 1u << 8,

    /* MI and 3D commands. */
    MI_NOOP = 0x00000000u,
    MI_BATCH_BUFFER_END = 0x0au << 23,
    MI_STORE_DATA_IMM_PPGTT = (0x20u << 23) | 2u,
    MI_LOAD_REGISTER_IMM = 0x22u << 23,
    MI_LRI_FORCE_POSTED = 1u << 12,
    MI_BATCH_BUFFER_START_PPGTT = (0x31u << 23) | (1u << 8) | 1u,
    PIPE_CONTROL_HDR = (3u << 29) | (3u << 27) | (2u << 24) | 4u,

    /* PIPE_CONTROL DWord 1 bits (gen90.xml). */
    PC_DEPTH_CACHE_FLUSH = 1u << 0,
    PC_STATE_CACHE_INV = 1u << 2,
    PC_CONST_CACHE_INV = 1u << 3,
    PC_VF_CACHE_INV = 1u << 4,
    PC_DC_FLUSH = 1u << 5,
    PC_PIPE_CONTROL_FLUSH = 1u << 7,
    PC_TEX_CACHE_INV = 1u << 10,
    PC_INST_CACHE_INV = 1u << 11,
    PC_RT_CACHE_FLUSH = 1u << 12,
    PC_POST_SYNC_IMM = 1u << 14,
    PC_TLB_INV = 1u << 18,
    PC_CS_STALL = 1u << 20,
    PC_DAT_GGTT = 1u << 24,

    /* Gen9 MOCS values matching Linux intel_mocs.c skl_mocs_table and Mesa isl.c. */
    MOCS_COUNT = 62,
    MOCS_LE_UNCACHED = 0x00000009u,  /* LE_1_UC | LE_TC_2_LLC_ELLC */
    MOCS_LE_PTE = 0x00000038u,       /* LE_0_PAGETABLE | LE_TC_2_LLC_ELLC | LE_LRUM(3) */
    MOCS_LE_CACHED = 0x0000003bu,    /* LE_3_WB | LE_TC_2_LLC_ELLC | LE_LRUM(3) */
    MOCS_L3_UC = 0x0010u,            /* L3_1_UC */
    MOCS_L3_WB = 0x0030u,            /* L3_3_WB */

    /* Gen9 RCS0 LRC and ring geometry. */
    RING_PAGES = 4,
    RING_BYTES = RING_PAGES * PAGE_SIZE,
    RING_MASK = RING_BYTES - 1,
    LRC_PPHWSP_PAGES = 1,
    LRC_STATE_PAGES = 22,
    LRC_TOTAL_PAGES = LRC_PPHWSP_PAGES + LRC_STATE_PAGES,
    CTX_GGTT_PAGES = RING_PAGES + LRC_TOTAL_PAGES,

    /* Context image register-state dword indices (page 1 of LRC). */
    CTX_CONTEXT_CONTROL_VAL = 3,
    CTX_RING_HEAD_VAL = 5,
    CTX_RING_TAIL_VAL = 7,
    CTX_PDP0_UDW_VAL = 49,
    CTX_PDP0_LDW_VAL = 51,

    /* HWS dword slots (in the kernel's global RCS0 HWS page). */
    HWS_SCRATCH_DWORD = 16,
    HWS_SEQNO_DWORD = 32,

    /* GGTT pool reserved at the top of the GGTT (never overlaps low UEFI GOP). */
    GGTT_POOL_PAGES = 4096, /* 16 MiB */
    GGTT_GUARD_PAGES = 256, /* 1 MiB guard at very top */
    GGTT_MAX_CTXS = 128,
};

#define GEN8_PAGE_PRESENT 1ull
#define GEN8_PAGE_RW      2ull
#define GEN8_PAGE_ADDR    0x0000fffffffff000ull
#define MASKED_ENABLE(b)  (((uint32_t)(b) << 16) | (uint32_t)(b))
#define MASKED_DISABLE(b) ((uint32_t)(b) << 16)

struct intel_ppgtt {
    uint64_t *pml4;
    uintptr_t pml4_phys;
};

struct intel_hw_ctx {
    struct intel_ppgtt *ppgtt;
    uint32_t hw_id;
    unsigned ggtt_slot;
    uint32_t ring_ggtt;
    uint32_t lrca_ggtt;
    uint32_t ring_tail;
    bool ran_once;
    void *ring_pages[RING_PAGES];
    void *lrc_pages[LRC_TOTAL_PAGES];
};

static struct pci_function *gpu_pci;
static uintptr_t mmio_base;
static uintptr_t ggtt_pte_base;
static uint64_t ggtt_bytes;
static uint32_t ggtt_pool_base;
static uint32_t hws_ggtt;
static uint32_t *hws_page;
static struct intel_gpu_info gpu_info;
static bool probed, started, hw_ready, forcewake_held, ctx_active;
static uint32_t csb_read;
static uint32_t active_seqno;
static uint32_t active_expected_tail;

/* Shared 4-level read-only scratch PPGTT hierarchy (4 kernel pages total). */
static void *scratch_page;
static uint64_t *scratch_pt, *scratch_pd, *scratch_pdp;
static uint64_t scratch_pte_ro, scratch_pt_pde, scratch_pd_pdpe, scratch_pdp_pml4e;
static unsigned kept_pages;

/* Bitmap of GGTT context slots (slot 0..GGTT_MAX_CTXS-1). */
static uint64_t ggtt_slot_used[GGTT_MAX_CTXS / 64];

/* Supported Gen9 Core (LLC-coherent) PCI device IDs from Mesa iris_pci_ids.h:
 * Skylake, Kaby Lake, Amber Lake, Coffee Lake, Whiskey Lake, Comet Lake. */
static bool is_gen9_core(uint16_t id) {
    static const uint16_t ids[] = {
        /* Skylake (SKL) */
        0x1902, 0x1906, 0x190a, 0x190b, 0x190e, 0x1912, 0x1913, 0x1915, 0x1916, 0x1917, 0x191a,
        0x191b, 0x191d, 0x191e, 0x1921, 0x1923, 0x1926, 0x1927, 0x192a, 0x192b, 0x192d, 0x1932,
        0x193a, 0x193b, 0x193d,
        /* Kaby Lake (KBL) & Amber Lake (AML-KBL) */
        0x5902, 0x5906, 0x5908, 0x590a, 0x590b, 0x590e, 0x5912, 0x5913, 0x5915, 0x5916, 0x5917,
        0x591a, 0x591b, 0x591c, 0x591d, 0x591e, 0x5921, 0x5923, 0x5926, 0x5927, 0x593b, 0x87c0,
        /* Coffee Lake (CFL), Whiskey Lake (WHL) & Amber Lake (AML-CFL) */
        0x87ca, 0x3e90, 0x3e91, 0x3e92, 0x3e93, 0x3e94, 0x3e96, 0x3e98, 0x3e99, 0x3e9a, 0x3e9b,
        0x3e9c, 0x3ea0, 0x3ea1, 0x3ea2, 0x3ea3, 0x3ea4, 0x3ea5, 0x3ea6, 0x3ea7, 0x3ea8, 0x3ea9,
        /* Comet Lake (CML) */
        0x9b21, 0x9b41, 0x9ba0, 0x9ba2, 0x9ba4, 0x9ba5, 0x9ba8, 0x9baa, 0x9bab, 0x9bac, 0x9bc0,
        0x9bc2, 0x9bc4, 0x9bc5, 0x9bc6, 0x9bc8, 0x9bca, 0x9bcb, 0x9bcc, 0x9be6, 0x9bf6,
    };
    for (unsigned i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i)
        if (ids[i] == id) return true;
    return false;
}

static uint32_t reg_read(uint32_t offset) { return mmio_read32(mmio_base + offset); }

static void reg_write(uint32_t offset, uint32_t value) { mmio_write32(mmio_base + offset, value); }

static bool wait_reg(uint32_t offset, uint32_t mask, uint32_t expected, uint32_t timeout_us) {
    uint64_t start = time_us();
    for (;;) {
        if ((reg_read(offset) & mask) == expected) return true;
        if (time_us() - start >= timeout_us) return false;
        arch_yield();
    }
}

static bool forcewake_domain(uint32_t req_reg, uint32_t ack_reg, bool on) {
    if (on) {
        reg_write(req_reg, MASKED_ENABLE(1));
        return wait_reg(ack_reg, 1, 1, 50000);
    }
    reg_write(req_reg, MASKED_DISABLE(1));
    (void)reg_read(ack_reg);
    return true;
}

bool intel_gpu_wake(void) {
    if (!started) return false;
    if (forcewake_held) return true;
    if (!forcewake_domain(FORCEWAKE_RENDER_GEN9, FORCEWAKE_ACK_RENDER_GEN9, true) ||
        !forcewake_domain(FORCEWAKE_BLITTER_GEN9, FORCEWAKE_ACK_BLITTER_GEN9, true)) {
        forcewake_domain(FORCEWAKE_RENDER_GEN9, FORCEWAKE_ACK_RENDER_GEN9, false);
        forcewake_domain(FORCEWAKE_BLITTER_GEN9, FORCEWAKE_ACK_BLITTER_GEN9, false);
        return false;
    }
    forcewake_held = true;
    return true;
}

void intel_gpu_idle(void) {
    if (!forcewake_held) return;
    forcewake_domain(FORCEWAKE_BLITTER_GEN9, FORCEWAKE_ACK_BLITTER_GEN9, false);
    forcewake_domain(FORCEWAKE_RENDER_GEN9, FORCEWAKE_ACK_RENDER_GEN9, false);
    forcewake_held = false;
}

static void ggtt_write_pte(uint32_t ggtt_addr, uint64_t entry) {
    uintptr_t slot = ggtt_pte_base + (uintptr_t)(ggtt_addr >> 12) * 8u;
    *(volatile uint64_t *)slot = entry;
}

static void ggtt_flush(void) {
    reg_write(GFX_FLSH_CNTL_GEN6, 0);
    (void)reg_read(GFX_FLSH_CNTL_GEN6);
}

static void ggtt_map_pages(uint32_t ggtt_addr, void *const *pages, unsigned count) {
    for (unsigned i = 0; i < count; ++i)
        ggtt_write_pte(ggtt_addr + i * PAGE_SIZE, (uint64_t)(uintptr_t)pages[i] | GEN8_PAGE_PRESENT);
    ggtt_flush();
}

static void ggtt_unmap_pages(uint32_t ggtt_addr, unsigned count) {
    uint64_t blank = (uint64_t)(uintptr_t)scratch_page | GEN8_PAGE_PRESENT;
    for (unsigned i = 0; i < count; ++i) ggtt_write_pte(ggtt_addr + i * PAGE_SIZE, blank);
    ggtt_flush();
}

static void program_pat_and_mocs(void) {
    /* Linux bdw_setup_private_ppat: PAT 0 = WB|LLC (0x07), PAT 1 = WC|LLCELLC,
     * PAT 2 = WT|LLCELLC, PAT 3 = UC, PAT 4..7 = WB|LLCELLC|AGE(0..3). */
    reg_write(GEN8_PRIVATE_PAT_LO, 0x002a1907u);
    reg_write(GEN8_PRIVATE_PAT_HI, 0x3b2b1b0bu);

    /* Global L3CC MOCS table (32 registers, 2 16-bit entries each). */
    reg_write(GEN9_LNCFCMOCS_BASE, ((uint32_t)MOCS_L3_WB << 16) | MOCS_L3_UC);
    for (unsigned i = 1; i < 32; ++i)
        reg_write(GEN9_LNCFCMOCS_BASE + i * 4u, ((uint32_t)MOCS_L3_WB << 16) | MOCS_L3_WB);

    /* Initial RCS0 GFX MOCS table (also emitted per-context in each LRC's first ring). */
    reg_write(GEN9_GFX_MOCS_BASE + 0, MOCS_LE_UNCACHED);
    reg_write(GEN9_GFX_MOCS_BASE + 4, MOCS_LE_PTE);
    reg_write(GEN9_GFX_MOCS_BASE + 8, MOCS_LE_CACHED);
    for (unsigned i = 3; i < MOCS_COUNT; ++i)
        reg_write(GEN9_GFX_MOCS_BASE + i * 4u, MOCS_LE_PTE);
}

/* An RCS0-only reset the way Linux i915 prepares one: stop the command
 * streamer, ask for the reset and reset only once the engine says it is
 * ready (i915's gen8_reset_engines warns that resetting a Kaby Lake engine
 * mid-batch can hang the system). An engine that never resets stays stopped:
 * the GPU is then off for the boot. Such an engine hangs the whole PC the
 * first time every CPU halts with C1E on (the OptiPlex 7050 never woke, and
 * its watchdog restarted it), so halts stay in plain C1 from then on. */
static bool reset_rcs0(void) {
    if (!intel_gpu_wake()) return false;
    reg_write(RING_MI_MODE, MASKED_ENABLE(STOP_RING));
    (void)wait_reg(RING_MI_MODE, MODE_IDLE, MODE_IDLE, 20000);
    reg_write(RING_RESET_CTL, MASKED_ENABLE(RESET_CTL_REQUEST_RESET));
    bool ok = wait_reg(RING_RESET_CTL, RESET_CTL_READY_TO_RESET, RESET_CTL_READY_TO_RESET, 20000);
    if (ok) {
        reg_write(GEN6_GDRST, GEN6_GRDOM_RENDER);
        ok = wait_reg(GEN6_GDRST, GEN6_GRDOM_RENDER, 0, 20000);
    }
    reg_write(RING_RESET_CTL, MASKED_DISABLE(RESET_CTL_REQUEST_RESET));
    (void)reg_read(RING_RESET_CTL);
    if (!ok) {
        x86_wrmsr(MSR_POWER_CTL, x86_rdmsr(MSR_POWER_CTL) & ~(uint64_t)POWER_CTL_C1E);
        pc_log("gpu: intel render engine would not reset; C1E off for this boot");
        return false;
    }
    reg_write(RING_MI_MODE, MASKED_DISABLE(STOP_RING));

    program_pat_and_mocs();
    uint32_t fault = reg_read(RING_FAULT_REG);
    if (fault & RING_FAULT_VALID) reg_write(RING_FAULT_REG, fault & ~RING_FAULT_VALID);
    reg_write(RING_HWS_PGA, hws_ggtt);
    (void)reg_read(RING_HWS_PGA);
    reg_write(RING_HWSTAM, 0xffffffffu);
    reg_write(RING_IMR, 0xffffffffu);
    reg_write(RING_MODE_GEN7, MASKED_ENABLE(GFX_RUN_LIST_ENABLE));
    (void)reg_read(RING_MODE_GEN7);

    /* Synchronize CSB read pointer to hardware's current write pointer.
     * After reset Gen9 sets the write pointer to 7 (empty; first event lands
     * at index 0), so initialize csb_read to 5 (GEN8_CSB_ENTRIES - 1). */
    uint32_t csb = reg_read(RING_CONTEXT_STATUS_PTR);
    uint32_t hw_write = csb & 7u;
    csb_read = hw_write < 6u ? hw_write : 5u;
    reg_write(RING_CONTEXT_STATUS_PTR, (0x0700u << 16) | (csb_read << 8));
    (void)reg_read(RING_CONTEXT_STATUS_PTR);
    ctx_active = false;
    active_seqno = 0;
    return true;
}

bool intel_gpu_reset(void) { return started && reset_rcs0(); }

/* Read Gen9 Core slice/subslice/EU fuses and CS timestamp frequency. */
static bool read_topology_and_clock(void) {
    if (!intel_gpu_wake()) return false;
    uint32_t fuse2 = reg_read(GEN8_FUSE2);
    uint32_t slice_mask = (fuse2 >> 25) & 0x7u;
    uint32_t ss_dis = (fuse2 >> 20) & 0xfu;
    unsigned max_slices = 0, max_ss = (ss_dis & 0x8u) ? 3u : 4u;
    uint32_t ss_mask = (~ss_dis) & ((1u << max_ss) - 1u);
    unsigned eu_total = 0;
    uint32_t eu_dis[3] = {reg_read(GEN8_EU_DISABLE0), reg_read(GEN8_EU_DISABLE0 + 4),
                          reg_read(GEN8_EU_DISABLE0 + 8)};
    uint32_t ctc = reg_read(CTC_MODE);
    uint32_t ts_override = (ctc & 1u) ? reg_read(GEN9_TIMESTAMP_OVERRIDE) : 0;
    intel_gpu_idle();

    if (!slice_mask || !ss_mask) return false;
    for (unsigned s = 0; s < 3; ++s) {
        if (!(slice_mask & (1u << s))) continue;
        max_slices = s + 1;
        gpu_info.subslice_masks[s] = (uint8_t)ss_mask;
        for (unsigned ss = 0; ss < max_ss; ++ss) {
            if (!(ss_mask & (1u << ss))) continue;
            uint8_t eu_en = (uint8_t)(~(eu_dis[s] >> (ss * 8)) & 0xffu);
            gpu_info.eu_masks[s * max_ss + ss] = eu_en;
            eu_total += (unsigned)__builtin_popcount(eu_en);
        }
    }
    if (!eu_total) return false;

    uint32_t freq = 24000000u;
    if (!(ctc & 1u)) {
        unsigned shift = 3u - ((ctc >> 1) & 3u);
        freq >>= shift;
    } else if (ts_override) {
        uint32_t base_freq = ((ts_override & 0x3ffu) + 1u) * 1000000u;
        uint32_t frac_freq = 1000000u / (((ts_override >> 12) & 0xfu) + 1u);
        freq = base_freq + frac_freq;
    } else {
        freq = 12000000u;
    }

    gpu_info.slice_mask = slice_mask;
    gpu_info.subslice_mask = ss_mask;
    gpu_info.eu_total = eu_total;
    gpu_info.max_slices = max_slices;
    gpu_info.max_subslices = max_ss;
    gpu_info.max_eus_per_subslice = 8;
    gpu_info.timestamp_frequency = freq;
    gpu_info.gtt_size = 1ull << 48;
    return true;
}

void intel_gpu_probe(struct platform_devices *d) {
    gpu_pci = 0;
    probed = started = hw_ready = false;
    for (unsigned i = 0;; ++i) {
        struct pci_function *f = pci_find(0x030000, 0xff0000, i);
        if (!f) break;
        if (f->vendor != PCI_VENDOR_INTEL || !is_gen9_core(f->id)) continue;
        if (f->bar_size[0] < 0x00400000ull) {
            pc_log("gpu: intel %04x:%04x BAR0 too small (%llu)", f->vendor, f->id,
                   (unsigned long long)f->bar_size[0]);
            continue;
        }
        if (!pci_map(d, f, 0)) {
            pc_log("gpu: intel %04x:%04x BAR0 map failed", f->vendor, f->id);
            continue;
        }
        gpu_pci = f;
        probed = true;
        pc_log("gpu: intel %04x:%04x at %02x:%02x.%u BAR0 %llx (%llu bytes)", f->vendor, f->id,
               f->bus, f->device, f->function, (unsigned long long)f->bar[0],
               (unsigned long long)f->bar_size[0]);
        return;
    }
}

void intel_gpu_start(void) {
    if (!probed || !gpu_pci || !gpu_pci->mapped[0]) return;
    pci_enable(gpu_pci);
    mmio_base = gpu_pci->mapped[0];
    uint64_t half = gpu_pci->bar_size[0] / 2u;
    ggtt_pte_base = mmio_base + half;

    uint32_t mggc = pci_read32(gpu_pci, PCI_REG_MGGC);
    unsigned ggms = (mggc >> 6) & 3u;
    uint64_t pte_bytes = ggms ? (1ull << (20u + ggms)) : 0;
    if (pte_bytes > half) pte_bytes = half;
    if (pte_bytes < 0x200000ull) {
        pc_log("gpu: intel GGTT too small (mggc %x)", mggc);
        return;
    }
    ggtt_bytes = (pte_bytes / 8u) * PAGE_SIZE;
    if (ggtt_bytes > 0x100000000ull) ggtt_bytes = 0x100000000ull;
    uint64_t pool_bytes = (uint64_t)(GGTT_POOL_PAGES + GGTT_GUARD_PAGES) * PAGE_SIZE;
    if (ggtt_bytes <= pool_bytes * 2u) {
        pc_log("gpu: intel GGTT span too small (%llx)", (unsigned long long)ggtt_bytes);
        return;
    }
    ggtt_pool_base = (uint32_t)(ggtt_bytes - pool_bytes);

    gpu_info = (struct intel_gpu_info){
        .vendor_id = gpu_pci->vendor,
        .device_id = gpu_pci->id,
        .revision = pci_read32(gpu_pci, PCI_REG_REVISION) & 0xffu,
    };
    started = true;
    if (!read_topology_and_clock()) {
        started = false;
        pc_log("gpu: intel fuse/clock probe failed");
        return;
    }
    pc_log("gpu: intel %04x rev %u: %u slices (mask %x), %u EUs, %u Hz, GGTT %llu MiB",
           gpu_info.device_id, gpu_info.revision, gpu_info.max_slices, gpu_info.slice_mask,
           gpu_info.eu_total, gpu_info.timestamp_frequency,
           (unsigned long long)(ggtt_bytes >> 20));
}

bool intel_gpu_available(void) { return started; }

void intel_gpu_info(struct intel_gpu_info *info) { *info = gpu_info; }

unsigned intel_gpu_kept_pages(void) { return kept_pages; }

/* 4-level 48-bit PPGTT backed by a shared read-only scratch hierarchy. */
static bool init_scratch_hierarchy(void) {
    if (scratch_page) return true;
    scratch_page = pages_alloc(1, 1);
    scratch_pt = pages_alloc(1, 1);
    scratch_pd = pages_alloc(1, 1);
    scratch_pdp = pages_alloc(1, 1);
    hws_page = pages_alloc(1, 1);
    if (!scratch_page || !scratch_pt || !scratch_pd || !scratch_pdp || !hws_page) {
        if (scratch_page) pages_free(scratch_page, 1);
        if (scratch_pt) pages_free(scratch_pt, 1);
        if (scratch_pd) pages_free(scratch_pd, 1);
        if (scratch_pdp) pages_free(scratch_pdp, 1);
        if (hws_page) pages_free(hws_page, 1);
        scratch_page = 0;
        scratch_pt = scratch_pd = scratch_pdp = 0;
        hws_page = 0;
        return false;
    }
    kept_pages = 5;

    /* Scratch leaf PTE is read-only (present, no RW bit); upper levels RW so
     * hardware walks succeed to the scratch leaf on speculative reads. */
    scratch_pte_ro = (uint64_t)(uintptr_t)scratch_page | GEN8_PAGE_PRESENT;
    scratch_pt_pde = (uint64_t)(uintptr_t)scratch_pt | GEN8_PAGE_PRESENT | GEN8_PAGE_RW;
    scratch_pd_pdpe = (uint64_t)(uintptr_t)scratch_pd | GEN8_PAGE_PRESENT | GEN8_PAGE_RW;
    scratch_pdp_pml4e = (uint64_t)(uintptr_t)scratch_pdp | GEN8_PAGE_PRESENT | GEN8_PAGE_RW;
    for (unsigned i = 0; i < 512; ++i) {
        scratch_pt[i] = scratch_pte_ro;
        scratch_pd[i] = scratch_pt_pde;
        scratch_pdp[i] = scratch_pd_pdpe;
    }

    hws_ggtt = ggtt_pool_base;
    void *hws_ptr = hws_page;
    ggtt_map_pages(hws_ggtt, &hws_ptr, 1);
    return true;
}

struct intel_ppgtt *intel_ppgtt_create(void) {
    if (!scratch_page) return 0;
    struct intel_ppgtt *ppgtt = pages_alloc(1, 1);
    uint64_t *pml4 = pages_alloc(1, 1);
    if (!ppgtt || !pml4) {
        if (ppgtt) pages_free(ppgtt, 1);
        if (pml4) pages_free(pml4, 1);
        return 0;
    }
    for (unsigned i = 0; i < 512; ++i) pml4[i] = scratch_pdp_pml4e;
    ppgtt->pml4 = pml4;
    ppgtt->pml4_phys = (uintptr_t)pml4;
    return ppgtt;
}

void intel_ppgtt_destroy(struct intel_ppgtt *ppgtt) {
    if (!ppgtt) return;
    if (ppgtt->pml4) {
        for (unsigned l4 = 0; l4 < 512; ++l4) {
            if (ppgtt->pml4[l4] == scratch_pdp_pml4e) continue;
            uint64_t *pdp = (uint64_t *)(uintptr_t)(ppgtt->pml4[l4] & GEN8_PAGE_ADDR);
            for (unsigned l3 = 0; l3 < 512; ++l3) {
                if (pdp[l3] == scratch_pd_pdpe) continue;
                uint64_t *pd = (uint64_t *)(uintptr_t)(pdp[l3] & GEN8_PAGE_ADDR);
                for (unsigned l2 = 0; l2 < 512; ++l2) {
                    if (pd[l2] == scratch_pt_pde) continue;
                    uint64_t *pt = (uint64_t *)(uintptr_t)(pd[l2] & GEN8_PAGE_ADDR);
                    pages_free(pt, 1);
                }
                pages_free(pd, 1);
            }
            pages_free(pdp, 1);
        }
        pages_free(ppgtt->pml4, 1);
    }
    pages_free(ppgtt, 1);
}

/* The pages intel_ppgtt_destroy would free. */
static unsigned ppgtt_page_count(const struct intel_ppgtt *ppgtt) {
    unsigned count = 2;
    for (unsigned l4 = 0; l4 < 512; ++l4) {
        if (ppgtt->pml4[l4] == scratch_pdp_pml4e) continue;
        const uint64_t *pdp = (const uint64_t *)(uintptr_t)(ppgtt->pml4[l4] & GEN8_PAGE_ADDR);
        ++count;
        for (unsigned l3 = 0; l3 < 512; ++l3) {
            if (pdp[l3] == scratch_pd_pdpe) continue;
            const uint64_t *pd = (const uint64_t *)(uintptr_t)(pdp[l3] & GEN8_PAGE_ADDR);
            ++count;
            for (unsigned l2 = 0; l2 < 512; ++l2) count += pd[l2] != scratch_pt_pde;
        }
    }
    return count;
}

static uint64_t *ppgtt_ensure(uint64_t *entry, uint64_t scratch_entry, uint64_t child_fill) {
    if (*entry != scratch_entry) return (uint64_t *)(uintptr_t)(*entry & GEN8_PAGE_ADDR);
    uint64_t *table = pages_alloc(1, 1);
    if (!table) return 0;
    for (unsigned i = 0; i < 512; ++i) table[i] = child_fill;
    *entry = (uint64_t)(uintptr_t)table | GEN8_PAGE_PRESENT | GEN8_PAGE_RW;
    return table;
}

bool intel_ppgtt_map(struct intel_ppgtt *ppgtt, uint64_t gpu_va, const uintptr_t *phys_pages,
                     unsigned count, bool writable) {
    if (!ppgtt || !ppgtt->pml4 || !phys_pages || !count || (gpu_va & (PAGE_SIZE - 1))) return false;
    if (gpu_va >= (1ull << 48) || (uint64_t)count * PAGE_SIZE > (1ull << 48) - gpu_va) return false;
    uint64_t flags = GEN8_PAGE_PRESENT | (writable ? GEN8_PAGE_RW : 0ull);
    for (unsigned i = 0; i < count; ++i) {
        uint64_t va = gpu_va + (uint64_t)i * PAGE_SIZE;
        uint64_t *pdp =
            ppgtt_ensure(&ppgtt->pml4[(va >> 39) & 511u], scratch_pdp_pml4e, scratch_pd_pdpe);
        uint64_t *pd = pdp ? ppgtt_ensure(&pdp[(va >> 30) & 511u], scratch_pd_pdpe, scratch_pt_pde)
                           : 0;
        uint64_t *pt =
            pd ? ppgtt_ensure(&pd[(va >> 21) & 511u], scratch_pt_pde, scratch_pte_ro) : 0;
        if (!pt) {
            if (i) intel_ppgtt_unmap(ppgtt, gpu_va, i);
            return false;
        }
        pt[(va >> 12) & 511u] = (uint64_t)(phys_pages[i] & GEN8_PAGE_ADDR) | flags;
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return true;
}

void intel_ppgtt_unmap(struct intel_ppgtt *ppgtt, uint64_t gpu_va, unsigned count) {
    if (!ppgtt || !ppgtt->pml4 || !count || (gpu_va & (PAGE_SIZE - 1))) return;
    if (gpu_va >= (1ull << 48) || (uint64_t)count * PAGE_SIZE > (1ull << 48) - gpu_va) return;
    for (unsigned i = 0; i < count; ++i) {
        uint64_t va = gpu_va + (uint64_t)i * PAGE_SIZE;
        uint64_t e4 = ppgtt->pml4[(va >> 39) & 511u];
        if (e4 == scratch_pdp_pml4e) continue;
        uint64_t *pdp = (uint64_t *)(uintptr_t)(e4 & GEN8_PAGE_ADDR);
        uint64_t e3 = pdp[(va >> 30) & 511u];
        if (e3 == scratch_pd_pdpe) continue;
        uint64_t *pd = (uint64_t *)(uintptr_t)(e3 & GEN8_PAGE_ADDR);
        uint64_t e2 = pd[(va >> 21) & 511u];
        if (e2 == scratch_pt_pde) continue;
        uint64_t *pt = (uint64_t *)(uintptr_t)(e2 & GEN8_PAGE_ADDR);
        pt[(va >> 12) & 511u] = scratch_pte_ro;
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

/* GGTT context slot allocator (slot 0 starts 1 page past hws_ggtt). */
static int alloc_ggtt_slot(void) {
    for (unsigned i = 0; i < GGTT_MAX_CTXS; ++i) {
        uint64_t bit = 1ull << (i & 63u);
        if (!(ggtt_slot_used[i >> 6] & bit)) {
            ggtt_slot_used[i >> 6] |= bit;
            return (int)i;
        }
    }
    return -1;
}

static void free_ggtt_slot(unsigned slot) {
    if (slot < GGTT_MAX_CTXS) ggtt_slot_used[slot >> 6] &= ~(1ull << (slot & 63u));
}

/* Populate Gen9 RCS0 LRC register-state page (page 1 of LRC), matching Intel's
 * gfx8_context.h and Linux intel_lrc_reg.h dword-for-dword. */
static void init_lrc_image(struct intel_hw_ctx *ctx) {
    for (unsigned i = 0; i < RING_PAGES; ++i) memset(ctx->ring_pages[i], 0, PAGE_SIZE);
    for (unsigned i = 0; i < LRC_TOTAL_PAGES; ++i) memset(ctx->lrc_pages[i], 0, PAGE_SIZE);

    uint32_t *r = (uint32_t *)ctx->lrc_pages[1];
    unsigned n = 0;
    r[n++] = MI_NOOP;
    r[n++] = MI_LOAD_REGISTER_IMM | MI_LRI_FORCE_POSTED | (2u * 14u - 1u);
    r[n++] = 0x2244u; /* RING_CONTEXT_CONTROL */
    r[n++] = 0x00090009u; /* Inhibit Sync Switch | Engine Context Restore Inhibit */
    r[n++] = 0x2034u; /* RING_HEAD */
    r[n++] = 0;
    r[n++] = 0x2030u; /* RING_TAIL */
    r[n++] = 0;
    r[n++] = 0x2038u; /* RING_START */
    r[n++] = ctx->ring_ggtt;
    r[n++] = 0x203cu; /* RING_CTL */
    r[n++] = (RING_BYTES - PAGE_SIZE) | 1u;
    r[n++] = 0x2168u; /* BB_HEAD_U */
    r[n++] = 0;
    r[n++] = 0x2140u; /* BB_HEAD_L */
    r[n++] = 0;
    r[n++] = 0x2110u; /* BB_STATE */
    r[n++] = 0;
    r[n++] = 0x211cu; /* SECOND_BB_HEAD_U */
    r[n++] = 0;
    r[n++] = 0x2114u; /* SECOND_BB_HEAD_L */
    r[n++] = 0;
    r[n++] = 0x2118u; /* SECOND_BB_STATE */
    r[n++] = 0;
    r[n++] = 0x21c0u; /* BB_PER_CTX_PTR */
    r[n++] = 0;
    r[n++] = 0x21c4u; /* RCS_INDIRECT_CTX */
    r[n++] = 0;
    r[n++] = 0x21c8u; /* RCS_INDIRECT_CTX_OFFSET */
    r[n++] = 0;
    r[n++] = MI_NOOP;
    r[n++] = MI_NOOP;
    r[n++] = MI_NOOP;

    r[n++] = MI_LOAD_REGISTER_IMM | MI_LRI_FORCE_POSTED | (2u * 9u - 1u);
    r[n++] = 0x23a8u; /* CTX_TIMESTAMP */
    r[n++] = 0;
    r[n++] = 0x228cu; /* PDP3_UDW */
    r[n++] = 0;
    r[n++] = 0x2288u; /* PDP3_LDW */
    r[n++] = 0;
    r[n++] = 0x2284u; /* PDP2_UDW */
    r[n++] = 0;
    r[n++] = 0x2280u; /* PDP2_LDW */
    r[n++] = 0;
    r[n++] = 0x227cu; /* PDP1_UDW */
    r[n++] = 0;
    r[n++] = 0x2278u; /* PDP1_LDW */
    r[n++] = 0;
    r[n++] = 0x2274u; /* PDP0_UDW (48-bit PML4 upper) */
    r[n++] = (uint32_t)(ctx->ppgtt->pml4_phys >> 32);
    r[n++] = 0x2270u; /* PDP0_LDW (48-bit PML4 lower) */
    r[n++] = (uint32_t)ctx->ppgtt->pml4_phys;
    for (unsigned i = 0; i < 13; ++i) r[n++] = MI_NOOP;

    r[n++] = MI_LOAD_REGISTER_IMM | 1u;
    r[n++] = 0x20c8u; /* R_PWR_CLK_STATE (RPCS override off: all fused units on) */
    r[n++] = 0;
    r[n++] = MI_BATCH_BUFFER_END;

    ctx->ring_tail = 0;
    ctx->ran_once = false;
}

struct intel_hw_ctx *intel_ctx_create(struct intel_ppgtt *ppgtt, uint32_t hw_id) {
    if (!ppgtt || !hw_id) return 0;
    int slot = alloc_ggtt_slot();
    if (slot < 0) return 0;
    struct intel_hw_ctx *ctx = pages_alloc(1, 1);
    if (!ctx) {
        free_ggtt_slot((unsigned)slot);
        return 0;
    }
    ctx->ppgtt = ppgtt;
    ctx->hw_id = hw_id;
    ctx->ggtt_slot = (unsigned)slot;
    ctx->ring_ggtt = hws_ggtt + PAGE_SIZE + (unsigned)slot * CTX_GGTT_PAGES * PAGE_SIZE;
    ctx->lrca_ggtt = ctx->ring_ggtt + RING_BYTES;

    for (unsigned i = 0; i < RING_PAGES; ++i) {
        ctx->ring_pages[i] = pages_alloc(1, 1);
        if (!ctx->ring_pages[i]) goto fail;
    }
    for (unsigned i = 0; i < LRC_TOTAL_PAGES; ++i) {
        ctx->lrc_pages[i] = pages_alloc(1, 1);
        if (!ctx->lrc_pages[i]) goto fail;
    }

    ggtt_map_pages(ctx->ring_ggtt, ctx->ring_pages, RING_PAGES);
    ggtt_map_pages(ctx->lrca_ggtt, ctx->lrc_pages, LRC_TOTAL_PAGES);
    init_lrc_image(ctx);
    return ctx;

fail:
    intel_ctx_destroy(ctx);
    return 0;
}

void intel_ctx_reset_state(struct intel_hw_ctx *ctx) {
    if (ctx) init_lrc_image(ctx);
}

void intel_ctx_destroy(struct intel_hw_ctx *ctx) {
    if (!ctx) return;
    if (ctx->ring_pages[0]) ggtt_unmap_pages(ctx->ring_ggtt, RING_PAGES);
    if (ctx->lrc_pages[0]) ggtt_unmap_pages(ctx->lrca_ggtt, LRC_TOTAL_PAGES);
    for (unsigned i = 0; i < RING_PAGES; ++i)
        if (ctx->ring_pages[i]) pages_free(ctx->ring_pages[i], 1);
    for (unsigned i = 0; i < LRC_TOTAL_PAGES; ++i)
        if (ctx->lrc_pages[i]) pages_free(ctx->lrc_pages[i], 1);
    free_ggtt_slot(ctx->ggtt_slot);
    pages_free(ctx, 1);
}

static void ring_emit(struct intel_hw_ctx *ctx, uint32_t dword) {
    uint32_t offset = ctx->ring_tail;
    uint32_t *page = (uint32_t *)ctx->ring_pages[offset >> 12];
    page[(offset & (PAGE_SIZE - 1)) >> 2] = dword;
    ctx->ring_tail = (offset + 4u) & RING_MASK;
}

static void ring_emit_pipe_control(struct intel_hw_ctx *ctx, uint32_t flags, uint32_t ggtt_addr,
                                   uint32_t imm) {
    ring_emit(ctx, PIPE_CONTROL_HDR);
    ring_emit(ctx, flags);
    ring_emit(ctx, ggtt_addr);
    ring_emit(ctx, 0);
    ring_emit(ctx, imm);
    ring_emit(ctx, 0);
}

static void ring_emit_mocs(struct intel_hw_ctx *ctx) {
    ring_emit(ctx, MI_LOAD_REGISTER_IMM | (2u * MOCS_COUNT - 1u));
    ring_emit(ctx, GEN9_GFX_MOCS_BASE + 0);
    ring_emit(ctx, MOCS_LE_UNCACHED);
    ring_emit(ctx, GEN9_GFX_MOCS_BASE + 4);
    ring_emit(ctx, MOCS_LE_PTE);
    ring_emit(ctx, GEN9_GFX_MOCS_BASE + 8);
    ring_emit(ctx, MOCS_LE_CACHED);
    for (unsigned i = 3; i < MOCS_COUNT; ++i) {
        ring_emit(ctx, GEN9_GFX_MOCS_BASE + i * 4u);
        ring_emit(ctx, MOCS_LE_PTE);
    }
}

bool intel_gpu_submit(struct intel_hw_ctx *ctx, uint64_t batch_gpu_va, uint32_t seqno) {
    if (!hw_ready || !ctx || (batch_gpu_va & 3u)) return false;
    if (!intel_gpu_wake()) return false;

    /* On a context's first run, program Gen9's per-context RCS0 MOCS table. */
    if (!ctx->ran_once) ring_emit_mocs(ctx);

    /* Invalidate TLBs and read caches before running the user batch. Gen9
     * needs an empty PIPE_CONTROL before one that invalidates the VF cache
     * (i915's gen8_emit_flush_rcs). */
    ring_emit_pipe_control(ctx, 0, 0, 0);
    ring_emit_pipe_control(ctx,
                           PC_CS_STALL | PC_TLB_INV | PC_INST_CACHE_INV | PC_TEX_CACHE_INV |
                               PC_STATE_CACHE_INV | PC_CONST_CACHE_INV | PC_VF_CACHE_INV |
                               PC_POST_SYNC_IMM | PC_DAT_GGTT,
                           hws_ggtt + HWS_SCRATCH_DWORD * 4u, 0);

    /* Execute the user batch non-privileged in the context's 48-bit PPGTT.
     * Gen9 MI_BATCH_BUFFER_START requires canonical sign-extension of bit 47. */
    uint64_t canon_va = (uint64_t)((int64_t)(batch_gpu_va << 16) >> 16);
    ring_emit(ctx, MI_BATCH_BUFFER_START_PPGTT);
    ring_emit(ctx, (uint32_t)canon_va);
    ring_emit(ctx, (uint32_t)(canon_va >> 32));

    /* Flush the render, depth and data caches, then write the completion
     * seqno to the kernel's global HWS page in a second PIPE_CONTROL. Both in
     * one (flush, write and CS stall together) never completes on Kaby Lake:
     * the engine stops inside it (i915's gen8_emit_fini_breadcrumb_rcs). */
    ring_emit_pipe_control(ctx, PC_RT_CACHE_FLUSH | PC_DEPTH_CACHE_FLUSH | PC_DC_FLUSH, 0, 0);
    ring_emit_pipe_control(ctx, PC_PIPE_CONTROL_FLUSH | PC_CS_STALL | PC_POST_SYNC_IMM | PC_DAT_GGTT,
                           hws_ggtt + HWS_SEQNO_DWORD * 4u, seqno);

    /* Gen9 requires RING_TAIL to be QWord (8-byte) aligned. */
    if (ctx->ring_tail & 4u) ring_emit(ctx, MI_NOOP);

    uint32_t *r = (uint32_t *)ctx->lrc_pages[1];
    r[CTX_RING_TAIL_VAL] = ctx->ring_tail;
    r[CTX_PDP0_UDW_VAL] = (uint32_t)(ctx->ppgtt->pml4_phys >> 32);
    r[CTX_PDP0_LDW_VAL] = (uint32_t)ctx->ppgtt->pml4_phys;
    /* CONTEXT_CONTROL: bit 3 inhibits synchronous context switches, bit 0
     * inhibits restoring the engine state (only on a context's first load,
     * when its image holds none). */
    if (ctx->ran_once)
        r[CTX_CONTEXT_CONTROL_VAL] = 0x00090008u;
    else
        r[CTX_CONTEXT_CONTROL_VAL] = 0x00090009u;
    ctx->ran_once = true;
    active_seqno = seqno;
    active_expected_tail = ctx->ring_tail;
    ctx_active = true;

    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    uint64_t desc = ((uint64_t)ctx->hw_id << 32) | (uint64_t)ctx->lrca_ggtt | GEN8_CTX_VALID |
                    GEN8_CTX_FORCE_PD_RESTORE | GEN8_CTX_LEGACY_64B | GEN8_CTX_PRIVILEGE;
    reg_write(RING_ELSP, 0);
    reg_write(RING_ELSP, 0);
    reg_write(RING_ELSP, (uint32_t)(desc >> 32));
    reg_write(RING_ELSP, (uint32_t)desc);
    (void)reg_read(RING_EXECLIST_STATUS_LO);
    return true;
}

void intel_gpu_progress(struct intel_gpu_progress *out) {
    *out = (struct intel_gpu_progress){0};
    if (!hw_ready || !hws_page) {
        out->idle = true;
        return;
    }
    out->seqno = __atomic_load_n(&hws_page[HWS_SEQNO_DWORD], __ATOMIC_ACQUIRE);
    if (!forcewake_held) {
        out->idle = !ctx_active;
        return;
    }

    uint32_t fault = reg_read(RING_FAULT_REG);
    if (fault & RING_FAULT_VALID) {
        out->fault = true;
        out->fault_reg = fault;
        reg_write(RING_FAULT_REG, fault & ~RING_FAULT_VALID);
    }

    /* Drain Context Status Buffer events to confirm the context has saved out
     * and gone idle before the driver touches LRC state again. */
    uint32_t csb = reg_read(RING_CONTEXT_STATUS_PTR);
    uint32_t hw_write = csb & 7u;
    if (hw_write < 6u) {
        while (csb_read != hw_write) {
            csb_read = (csb_read + 1u) % 6u;
            uint32_t status = reg_read(RING_CONTEXT_STATUS_BUF_LO + csb_read * 8u);
            if (status & (GEN8_CTX_STATUS_ACTIVE_IDLE | GEN8_CTX_STATUS_COMPLETE))
                ctx_active = false;
        }
        reg_write(RING_CONTEXT_STATUS_PTR, (0x0700u << 16) | (csb_read << 8));
    }

    /* Fallback: only after the submitted seqno has landed in HWS, treat
     * RING_HEAD catching RING_TAIL with EXECLIST_STATUS idle as complete. */
    if (ctx_active && active_seqno && out->seqno == active_seqno &&
        (reg_read(RING_HEAD) & 0x001ffffcu) == active_expected_tail) {
        uint32_t status_lo = reg_read(RING_EXECLIST_STATUS_LO);
        if (!(status_lo & 0x00008010u)) ctx_active = false;
    }
    out->idle = !ctx_active;
}

/* Boot-time self-test: submit a tiny PPGTT batch writing a known magic dword
 * to a mapped RW page, verify completion and LLC coherency, and verify that
 * a write targeting a read-only PPGTT page does not modify that page. */
static bool run_self_test(void) {
    struct intel_ppgtt *ppgtt = intel_ppgtt_create();
    struct intel_hw_ctx *ctx = ppgtt ? intel_ctx_create(ppgtt, 255) : 0;
    uint32_t *batch = pages_alloc(1, 1);
    uint32_t *rw_page = pages_alloc(1, 1);
    uint32_t *ro_page = pages_alloc(1, 1);
    bool ok = false;
    if (!ppgtt || !ctx || !batch || !rw_page || !ro_page) goto done;

    const uint64_t batch_va = 0x0000000100000000ull;
    const uint64_t rw_va = 0x0000000100001000ull;
    const uint64_t ro_va = 0x0000000100002000ull;
    uintptr_t bp = (uintptr_t)batch, rwp = (uintptr_t)rw_page, rop = (uintptr_t)ro_page;
    if (!intel_ppgtt_map(ppgtt, batch_va, &bp, 1, false) ||
        !intel_ppgtt_map(ppgtt, rw_va, &rwp, 1, true) ||
        !intel_ppgtt_map(ppgtt, ro_va, &rop, 1, false))
        goto done;

    /* Test 1: write 0x534f5332 ("SOS2") through 48-bit PPGTT to rw_va. */
    batch[0] = MI_STORE_DATA_IMM_PPGTT;
    batch[1] = (uint32_t)rw_va;
    batch[2] = (uint32_t)(rw_va >> 32);
    batch[3] = 0x534f5332u;
    batch[4] = MI_BATCH_BUFFER_END;
    hws_page[HWS_SEQNO_DWORD] = 0;

    hw_ready = true;
    if (!intel_gpu_submit(ctx, batch_va, 1)) goto done;
    uint64_t start = time_us();
    struct intel_gpu_progress p = {0};
    while (time_us() - start < 250000) {
        intel_gpu_progress(&p);
        if (p.fault || (p.seqno == 1 && p.idle)) break;
        arch_yield();
    }
    if (p.fault || p.seqno != 1 || !p.idle || rw_page[0] != 0x534f5332u) {
        pc_log("gpu: intel self-test write failed (seqno=%u idle=%u fault=%u val=%x)", p.seqno,
               p.idle, p.fault, rw_page[0]);
        goto done;
    }

    /* Test 2: PPGTT isolation — attempt a write to read-only ro_va and verify
     * ro_page stays zeroed (Gen9 drops RO writes or faults). */
    batch[0] = MI_STORE_DATA_IMM_PPGTT;
    batch[1] = (uint32_t)ro_va;
    batch[2] = (uint32_t)(ro_va >> 32);
    batch[3] = 0xdeadbeefu;
    batch[4] = MI_BATCH_BUFFER_END;
    if (!intel_gpu_submit(ctx, batch_va, 2)) goto done;
    start = time_us();
    while (time_us() - start < 250000) {
        intel_gpu_progress(&p);
        if (p.fault || (p.seqno == 2 && p.idle)) break;
        arch_yield();
    }
    if (ro_page[0] != 0) {
        pc_log("gpu: intel self-test isolation failed (ro_page=%x)", ro_page[0]);
        goto done;
    }
    if (p.fault || !p.idle) {
        if (!reset_rcs0()) goto done;
    }
    hws_page[HWS_SEQNO_DWORD] = 0;
    ok = true;
    pc_log("gpu: intel Gen9 self-test passed");

done:
    if (!ok) {
        hw_ready = false;
        /* An engine that would not reset may still use the test's pages:
         * they stay allocated for the boot, counted as the driver's so
         * process.c's leak check still balances. */
        if (ctx_active && !reset_rcs0()) {
            kept_pages += 4u + RING_PAGES + LRC_TOTAL_PAGES + ppgtt_page_count(ppgtt);
            pc_log("gpu: intel engine did not reset; the GPU stays off");
            intel_gpu_idle();
            return false;
        }
    }
    if (ctx) intel_ctx_destroy(ctx);
    if (ppgtt) intel_ppgtt_destroy(ppgtt);
    if (batch) pages_free(batch, 1);
    if (rw_page) pages_free(rw_page, 1);
    if (ro_page) pages_free(ro_page, 1);
    intel_gpu_idle();
    return ok;
}

bool intel_gpu_init_hw(void) {
    if (!started) return false;
    if (hw_ready) return true;
    if (!init_scratch_hierarchy()) return false;
    if (!reset_rcs0()) {
        intel_gpu_idle();
        return false;
    }
    return run_self_test();
}
