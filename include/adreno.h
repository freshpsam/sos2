#ifndef SOS2_ADRENO_H
#define SOS2_ADRENO_H
#include <stdbool.h>
#include <stdint.h>

/* An Adreno 3xx a board runs for the GPU service (kernel/protection/
 * gpu_adreno.c): the Nexus 5's Adreno 330 (boards/nexus5/gpu.c) and the
 * Redmi 2's Adreno 306 (boards/redmi2/gpu.c). The service owns the jobs and
 * every GPU address space; the board powers the GPU, programs its SMMU and
 * command processor, and reports what they did. All of it runs on CPU 0. */

/* The kernel's GPU addresses, below every page's (USER_BASE), in each
 * address space: the ring (read-only to the GPU) and a read-only page after
 * it, as the GPU reads ahead; the page's own page the end of each job writes
 * its timestamp to; zeros (read-only), one page repeated: as large as the
 * A306's tile memory, which its wipe draws from them, and a page past that;
 * and the page's checked command copies (read-only), with a read-only page
 * after them. */
enum {
    ADRENO_RING_IOVA = 0x01000000u,
    ADRENO_RING_BYTES = 0x8000u,
    ADRENO_FENCE_IOVA = 0x01010000u,
    ADRENO_ZERO_IOVA = 0x01011000u,
    ADRENO_ZERO_BYTES = 0x21000u,
    ADRENO_COPY_IOVA = 0x02000000u,
    ADRENO_COPY_BYTES = 0x00200000u,
};

/* The register a job's last packet writes its mark to (CP_SCRATCH_REG7),
 * which no page's commands may write (include/adreno_check.h). */
enum { ADRENO_MARK_REGISTER = 0x057f };

/* The command processor's packets (Mesa's adreno_pm4.xml): type 0 writes
 * count registers from reg, type 3 is an opcode and its count words. */
enum {
    CP_NOP = 0x10,
    CP_DRAW_INDX = 0x22,
    CP_WAIT_FOR_IDLE = 0x26,
    CP_SET_CONSTANT = 0x2d,
    CP_SET_BIN_DATA = 0x2f,
    CP_LOAD_STATE = 0x30,
    CP_DRAW_INDX_2 = 0x36,
    CP_INDIRECT_BUFFER_PFD = 0x37,
    CP_INVALIDATE_STATE = 0x3b,
    CP_MEM_WRITE = 0x3d,
    CP_INDIRECT_BUFFER_PFE = 0x3f,
    CP_EVENT_WRITE = 0x46,
    CP_ME_INIT = 0x48,
    CP_SET_BIN = 0x4c,
};

/* CP_LOAD_STATE's state blocks (adreno_pm4.xml state_block_id) and types:
 * textures' samplers (ST_SHADER) and descriptors (ST_CONSTANTS), their mipmap
 * addresses, and the vertex and fragment shaders' code and constants; and
 * where the state comes from, the packet or memory. */
enum {
    SB_VERT_TEX,
    SB_VERT_MIPADDR,
    SB_FRAG_TEX,
    SB_FRAG_MIPADDR,
    SB_VERT_SHADER,
    SB_FRAG_SHADER = 6
};

enum { ST_SHADER = 0, ST_CONSTANTS = 1, SS_DIRECT = 0, SS_INDIRECT = 4 };

/* CP_EVENT_WRITE's events. */
enum { CACHE_FLUSH_TS = 4, CACHE_FLUSH = 6, HLSQ_FLUSH = 7, ZPASS_DONE = 21 };

/* The query base pages set (CP_SCRATCH_REG4, freedreno's HW_QUERY_BASE_REG),
 * and the first of the two UCHE_CACHE_INVALIDATE registers. */
enum { A3XX_SCRATCH_REG4 = 0x057c, A3XX_UCHE_CACHE_INVALIDATE0 = 0x0ea0 };

static inline uint32_t adreno_type0(unsigned reg, unsigned count) {
    return ((count - 1) << 16) | reg;
}

static inline uint32_t adreno_type3(unsigned opcode, unsigned count) {
    return 0xc0000000u | ((count - 1) << 16) | (opcode << 8);
}

/* KGSL's A3xx start, on both boards (adreno_a3xx.c): the sixteen protected
 * register ranges (a3xx_protect_init), from CP_PROTECT_REG_0 (0x0460) with
 * CP_PROTECT_CTRL (0x045e) 7, and CP_ME_INIT's payload (a3xx_rb_init), with
 * protected mode on in word 14. */
static const uint32_t a3xx_protect[16] = {
    0x60000060, 0x62000080, 0x600000cc, 0x60000108, 0x64000140, 0x6000018c, 0x64000400, 0x65000700,
    0x610007b0, 0x610007d8, 0x620007e0, 0x62001178, 0x64001180, 0x60003300, 0x6600c000, 0x6e010000,
};
static const uint32_t a3xx_me_init[17] = {
    0x3f7, 0, 0, 0, 0x80, 0x100, 0x180, 0x6600, 0x150, 0x14e, 0x154, 1, 0, 0, 0x20000000, 0, 0};

/* Long-descriptor pages, as the Redmi 2's SMMU walks them: normal
 * non-cacheable (MAIR attribute 0), inner shareable, accessed, not global,
 * never executed; read-only adds AP[2]. */
#define ADRENO_LPAE_RW UINT64_C(0x0060000000000f43)
#define ADRENO_LPAE_RO (ADRENO_LPAE_RW | 0x80)

/* gmem_bytes: the tile memory (GMEM) the GPU is given. */
struct adreno_info {
    uint32_t gpu_id, chip_id, max_frequency, gmem_bytes;
};

/* stalled: since the last read, the command processor waited on a register
 * past the GPU's limit (an ME or PFP master split timeout, which KGSL leaves
 * out of its errors): no error, for the job most likely finishes (on the
 * Redmi 2, nearly every one within 40 ms), but one that does not is hung.
 * A3XX_STALLS: those two RBBM_INT_0 bits. A3XX_SMMU_FAULTS: a context bank's
 * FSR fault bits (translation, access, permission, external and the others;
 * not the format field, 0x200). */
#define A3XX_STALLS      0x00000018u
#define A3XX_SMMU_FAULTS 0xc00001feu

struct adreno_progress {
    uint32_t mark;  /* the last job mark written */
    uint32_t rptr;  /* where the command processor reads the ring, in words */
    uint32_t fault; /* nonzero: an SMMU fault (bit 31) or CP errors since the last read */
    bool stalled;
};

/* The GPU on: power, clocks, its SMMU on table ttbr0 (a first-level table's
 * physical address), the command processor started on the ring (ring:
 * ADRENO_RING_BYTES at ADRENO_RING_IOVA), which it writes its start-up
 * packets to from word 0, leaving the next free word in *wptr, and the mark
 * register zero. BUSY: a secure call is under way, try again later; FAILED:
 * it did not start, and is off again. Off, whatever it was doing, it is
 * powered down. Tile memory: the Nexus 5's is zeroed when it starts and
 * wiped by TrustZone when it stops; the A306's, inside the GPU, may keep
 * what the last page left across a stop. */
enum adreno_start { ADRENO_STARTED, ADRENO_START_BUSY, ADRENO_START_FAILED };
enum adreno_start adreno_power_on(uint32_t *ring, uint32_t ttbr0, uint32_t *wptr);
void adreno_power_off(void);
/* The GPU idle: another address space, the SMMU's TLB emptied. */
void adreno_table(uint32_t ttbr0);

/* The GPU idle, before another page's jobs may see what the last one left:
 * its tile memory (GMEM) zeroed at once, or by packets the board writes to
 * the ring from *wptr (leaving the next free word there), which run before
 * the next job. BUSY: not now, try again later. */
enum adreno_wipe { ADRENO_WIPED, ADRENO_WIPE_BUSY, ADRENO_WIPE_FAILED };
enum adreno_wipe adreno_gmem_wipe(uint32_t *wptr);
/* Entries of the current address space were removed: the TLB emptied. */
void adreno_tlb_flush(void);
/* The ring's words up to wptr are ready. */
void adreno_kick(uint32_t wptr);
void adreno_progress(struct adreno_progress *progress);
/* Whether the GPU can start: its microcode is in place. */
bool adreno_available(void);
void adreno_info(struct adreno_info *info);
#endif
