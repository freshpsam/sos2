#include "nexus5.h"
#include "platform.h"
#include "qcom/scm.h"
#include "qcom/smd.h"
#include "wire.h"

/* The audio DSP, LPASS's QDSP6, started as the stock kernel starts it
 * through TrustZone (arch/arm/mach-msm/peripheral-loader.c, pil-q6v5-lpass.c
 * and scm-pas.c of Google's hammerhead kernel): its firmware, the split
 * image Android keeps in /system/vendor/firmware (adsp.mdt, the ELF header
 * and program headers with the hash segment that signs them, and adsp.bNN,
 * each loadable segment n), read from the system partition, which SOS2
 * never writes. TrustZone takes the metadata (PAS init), the region the
 * segments fill (memory setup: they load at fixed addresses, 0x0DC00000 to
 * 0x0F000000, inside the firmware hole), and once they are in place checks
 * them and starts the DSP (auth and reset), after which the region is the
 * DSP's alone. Around those calls the crypto engine's clocks are voted on,
 * as scm-pas.c votes them, and the DSP's bus port to memory is clocked, as
 * pil_lpass_reset_trusted clocks it, for as long as the DSP runs. */
enum {
    REGION = 0x0dc00000,
    REGION_SIZE = 0x01400000,
    MDT_MAX = 8192,
    SEGMENTS = 32,
    PT_LOAD = 1,
    EM_QDSP6 = 164,
    GCC = 0xfc400000,
    CE1_CMD_RCGR = GCC + 0x1050,
    CE1_CFG_RCGR = GCC + 0x1054,
    CE1_CBCR = GCC + 0x1044,
    LPASS_Q6_AXI_CBCR = GCC + 0x11c0,
    BRANCH_VOTE = GCC + 0x1484,
    CE1_VOTES = 7 << 3, /* the crypto engine's AHB, AXI and core clocks */
    RCG_UPDATE = 1,
    RCG_FIELDS = 0x1f | 7 << 8,
    CE1_50M = 23 | 1 << 8, /* GPLL0 / 12, the table's lowest, which scm-pas.c asks */
    CLOCK_ENABLE = 1,
    CLOCK_OFF = 1u << 31,
    CLOCK_US = 10000,
    /* The bits of APCS's IPC register that ring the DSP. */
    RING_SMD = 8,
    RING_SMP2P = 10,
    EDGE_DSP = 1
};

/* Uncached, page-aligned and alone in its pages, as TrustZone may guard it
 * while it reads it. */
static uint8_t metadata[MDT_MAX] __attribute__((aligned(4096)));

/* The DSP left something unanswered and has said nothing since. */
static bool silent;

static void crypto_clocks(bool on) {
    uint32_t vote = mmio_read32(BRANCH_VOTE);
    write32(BRANCH_VOTE, on ? vote | CE1_VOTES : vote & ~(uint32_t)CE1_VOTES);
    if (!on) return;
    (void)wait_bits(CE1_CBCR, CLOCK_OFF, 0, CLOCK_US);
    if ((mmio_read32(CE1_CFG_RCGR) & RCG_FIELDS) != CE1_50M) {
        update32(CE1_CFG_RCGR, RCG_FIELDS, CE1_50M);
        update32(CE1_CMD_RCGR, RCG_UPDATE, RCG_UPDATE);
        (void)wait_bits(CE1_CMD_RCGR, RCG_UPDATE, 0, CLOCK_US);
    }
}

static bool open_file(const char *name, struct nexus5_file *file) {
    char path[] = "/vendor/firmware/adsp.mdt";
    memcpy(path + sizeof(path) - 4, name, 3);
    return nexus5_system_open(path, file);
}

/* The program headers: each loadable segment (not the hash segment) inside
 * the region, its file no larger than its memory. */
static bool valid(uint32_t size) {
    const uint8_t *p = metadata;
    if (size < 52 || memcmp(p, "\177ELF\1\1\1", 7) || le16(p + 16) != 2 ||
        le16(p + 18) != EM_QDSP6 || le32(p + 28) != 52 || le16(p + 42) != 32)
        return false;
    unsigned count = le16(p + 44);
    if (!count || count > SEGMENTS || 52 + count * 32 > size) return false;
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t *ph = p + 52 + i * 32;
        uint32_t address = le32(ph + 12), bytes = le32(ph + 16), memory = le32(ph + 20),
                 flags = le32(ph + 24);
        if (le32(ph) != PT_LOAD || (flags >> 24 & 7) == 2 || !memory) continue;
        if (bytes > memory || address < REGION || memory > REGION_SIZE ||
            address - REGION > REGION_SIZE - memory)
            return false;
    }
    return true;
}

/* The apps processor's SMP2P item for the DSP (SMEM 427 + its PID, 2), as
 * smp2p.c publishes it at the stock kernel's start: its header (magic,
 * version 1 with no features, local PID 0 and remote 2, 16 entries, none
 * valid), the version written last, then the DSP rung. The DSP's firmware
 * negotiates with it while it starts and serves no channel of the apps
 * processor's until it has, so it must exist first. */
enum { SMP2P_APPS_TO_DSP = 429, SMP2P_BYTES = 344, SMP2P_MAGIC = 0x504d5324 };

static bool smp2p(void) {
    uintptr_t item = nexus5_smem_alloc(SMP2P_APPS_TO_DSP, SMP2P_BYTES);
    if (!item) return false;
    for (unsigned i = 0; i < SMP2P_BYTES; i += 4) write32(item + i, 0);
    write32(item, SMP2P_MAGIC);
    write32(item + 8, 2u << 16);
    write32(item + 12, 16);
    write32(item + 4, 1);
    nexus5_ring(RING_SMP2P);
    return true;
}

/* The loader's place: the next program header, and how far into its file. */
static unsigned next_segment;
static uint32_t segment_done;
static bool started;

static bool begin(void) {
    struct nexus5_file mdt;
    if (!smp2p() || !open_file("mdt", &mdt) || !mdt.size || mdt.size > MDT_MAX ||
        !nexus5_system_read(&mdt, 0, metadata, mdt.size) || !valid((uint32_t)mdt.size) ||
        !qcom_scm_init())
        return false;
    crypto_clocks(true);
    bool initialized = qcom_scm_pas_init(QCOM_PAS_ADSP, (uintptr_t)metadata);
    bool accepted = initialized && qcom_scm_pas_memory(QCOM_PAS_ADSP, REGION, REGION_SIZE);
    if (initialized && !accepted) (void)qcom_scm_pas_stop(QCOM_PAS_ADSP);
    crypto_clocks(false);
    started = accepted;
    return accepted;
}

static void stop(void) {
    crypto_clocks(true);
    (void)qcom_scm_pas_stop(QCOM_PAS_ADSP);
    crypto_clocks(false);
}

/* The metadata first; then, a step at a time, up to 1 MiB of the next
 * segment's file, or its zeros once the file is in; and once every segment
 * is in place, the DSP started. */
enum nexus5_adsp_state nexus5_adsp_load_step(void) {
    if (!started) return begin() ? NEXUS5_ADSP_LOADING : NEXUS5_ADSP_FAILED;
    const uint8_t *p = metadata;
    for (unsigned count = le16(p + 44); next_segment < count; ++next_segment, segment_done = 0) {
        const uint8_t *ph = p + 52 + next_segment * 32;
        uint32_t address = le32(ph + 12), bytes = le32(ph + 16), memory = le32(ph + 20);
        if (le32(ph) != PT_LOAD || (le32(ph + 24) >> 24 & 7) == 2 || !memory) continue;
        if (segment_done < bytes) {
            char name[] = {'b', (char)('0' + next_segment / 10), (char)('0' + next_segment % 10)};
            struct nexus5_file file;
            uint32_t n = bytes - segment_done;
            if (n > (1u << 20)) n = 1u << 20;
            if (!open_file(name, &file) || file.size != bytes ||
                !nexus5_system_read(&file, segment_done,
                                    (void *)(uintptr_t)(address + segment_done), n)) {
                stop();
                return NEXUS5_ADSP_FAILED;
            }
            segment_done += n;
            return NEXUS5_ADSP_LOADING;
        }
        memset((void *)(uintptr_t)(address + bytes), 0, memory - bytes);
    }
    update32(LPASS_Q6_AXI_CBCR, CLOCK_ENABLE, CLOCK_ENABLE);
    (void)wait_bits(LPASS_Q6_AXI_CBCR, CLOCK_OFF, 0, CLOCK_US);
    crypto_clocks(true);
    bool running = qcom_scm_pas_start(QCOM_PAS_ADSP);
    if (!running) (void)qcom_scm_pas_stop(QCOM_PAS_ADSP);
    crypto_clocks(false);
    if (running) return NEXUS5_ADSP_STARTED;
    update32(LPASS_Q6_AXI_CBCR, CLOCK_ENABLE, 0);
    return NEXUS5_ADSP_FAILED;
}

static void ring(void *) {
    nexus5_ring(RING_SMD);
}

static bool open_link(struct nexus5_adsp_link *link) {
    struct nexus5_smem_channel c;
    return nexus5_smem_channel(link->name, EDGE_DSP, &c) && c.records_size == 40 &&
           smd_open(&link->channel, (volatile void *)c.records, c.records_size,
                    (volatile void *)c.fifo, c.fifo_size, ring, 0, time_us());
}

bool nexus5_adsp_poll(struct nexus5_adsp_link *link) {
    /* Room for any packet SMD carries: smd_receive leaves one that does not
     * fit in the FIFO, which would stop the link for good. */
    static uint8_t packet[SMD_PACKET_MAX] __attribute__((aligned(4)));
    if (link->state == NEXUS5_LINK_FAILED) return false;
    if (link->state == NEXUS5_LINK_CLOSED) {
        /* The DSP lists its channels a moment after it starts. */
        if (!open_link(link)) return false;
        link->state = NEXUS5_LINK_OPENING;
    }
    if (link->state == NEXUS5_LINK_OPENING) {
        int status = smd_poll(&link->channel, time_us());
        if (status == SMD_AGAIN) return true;
        link->state = status == SMD_OK ? NEXUS5_LINK_OPEN : NEXUS5_LINK_FAILED;
        if (status != SMD_OK) return false;
    }
    for (unsigned budget = 0; budget < 32; ++budget) {
        unsigned size;
        if (smd_receive(&link->channel, packet, sizeof(packet), &size, time_us()) != SMD_OK) break;
        silent = false;
        link->receive(packet, size);
    }
    if (link->channel.failed) link->state = NEXUS5_LINK_FAILED;
    return link->state == NEXUS5_LINK_OPEN;
}

bool nexus5_adsp_waiting(uint64_t start, uint64_t limit) {
    if (time_us() - start >= limit) silent = true;
    return !silent;
}

bool nexus5_adsp_silent(void) { return silent; }
