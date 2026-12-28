/* Pronto, the wireless subsystem (WCNSS): its image checked, its power,
 * clocks and radio chip brought up, its firmware started by the secure
 * monitor and given the board's calibration. */
#include "wcn.h"
#include "boot/runtime_files.h"
#include "process/kernel_io.h"
#include "qcom/scm.h"
#include "soc.h"
#include "wifi/setup.h"
#include "wire.h"

enum {
    PMU = 0x0a21c004,
    COM_CSR = 0x0a21c040,
    SOFT_RESET = 0x0a21c04c,
    SPARE = 0x0a21c088,
    IRIS_READ = 0x0a21c134,
    APCS_IPC = 0x0b011008
};

/* Stock wt88047 wcnss_vreg.c: reset, read register 4, retry an absent ID up to
 * five times, then reset again before XO configuration. A completed PMU reset
 * alone does not establish that the RF chip answered. HAL's later NV status
 * codes are not a reliable substitute for this hardware identification. */
enum {
    IRIS_BASE = 0x30,
    IRIS_RESET = 1u << 7,
    IRIS_RESET_BUSY = 1u << 8,
    IRIS_READ_START = 1u << 9,
    IRIS_READ_BUSY = 1u << 10,
    IRIS_XO_START = 1u << 3,
    IRIS_XO_BUSY = 1u << 6,
    IRIS_ATTEMPTS = 5
};

/* msm8916.dtsi: Pronto watchdog is GIC SPI 149 (INTID 181). Observe the
 * pending latch while masked; never enable, acknowledge or clear another
 * driver's interrupt. An inherited pending bit is not a new radio fault. */
enum { WDOG_PENDING = 0x0b000214, WDOG_BIT = 1u << 21 };

/* Stock SMEM IDs are selected by the writer's base plus the reader's PID:
 * APPS (base 427, PID 0) -> WCNSS (PID 4), and WCNSS (base 451) -> APPS.
 * Only the APPS-owned item may be allocated, cleared or written here. */
enum { SMP2P_APPS_TO_WCNSS = 431, SMP2P_WCNSS_TO_APPS = 451, SMP2P_BYTES = 344 };

enum {
    NOTIFY_ABSENT = 0,
    NOTIFY_VALID = 1,
    NOTIFY_UNPUBLISHED = 2,
    NOTIFY_NO_ENTRY = 3,
    NOTIFY_BUSY = 4,
    NOTIFY_NEGOTIATING = 5
};

enum {
    CRYPTO_CMD = 0x01816004,
    CRYPTO_CFG = 0x01816008,
    CRYPTO_CORE = 0x0181601c,
    CRYPTO_AXI = 0x01816020,
    CRYPTO_AHB = 0x01816024,
    SNOC_QOSGEN = 0x0182601c,
    PLL_VOTE = 0x01845000,
    CRYPTO_CFG_MASK = 0x10371f
};

enum { MEMORY_BYTES = 6 * 1024 * 1024, METADATA_BYTES = 256 * 1024 };
static unsigned char memory[MEMORY_BYTES] __attribute__((aligned(1048576)));
static unsigned char metadata[METADATA_BYTES] __attribute__((aligned(4096)));

/* Each state's line on the screen; what its time-out says; and the time a
 * state gets from its first poll on, after status painting and any preceding
 * secure call. Hardware requests arm their own waits instead. */
static const char starting[] = "Wi-Fi: starting radio oscillator";
static const struct {
    const char *status, *timeout;
    unsigned wait;
} stages[] = {
    [WB_SCM] = {"Wi-Fi: checking secure firmware", 0, 0},
    [WB_RPM] = {"Wi-Fi: opening power controller", "RPM channel discovery timed out", 5000000},
    [WB_POWER] = {"Wi-Fi: enabling power and RF clock", 0, 0},
    [WB_CLOCKS] = {"Wi-Fi: enabling shared bus clocks", 0, 0},
    [WB_CLOCK_PLL] = {"Wi-Fi: enabling crypto PLL", "WCNSS crypto PLL setup timed out", 0},
    [WB_CLOCK_UPDATE] = {"Wi-Fi: updating crypto clock", "WCNSS crypto clock update timed out", 0},
    [WB_CLOCK_READY] = {"Wi-Fi: enabling crypto bus clocks", "WCNSS crypto bus clocks timed out",
                        0},
    [WB_METADATA] = {"Wi-Fi: checking firmware metadata", 0, 0},
    [WB_MEMORY] = {"Wi-Fi: reserving firmware memory", 0, 0},
    [WB_COPY] = {"Wi-Fi: copying firmware", 0, 0},
    [WB_SMP2P] = {starting, "WCNSS shared-memory setup timed out", 5000000},
    [WB_IRIS_RESET] = {starting, "WCNSS IRIS reset timed out", 0},
    [WB_IRIS_READ] = {starting, "WCNSS radio detection timed out", 0},
    [WB_IRIS_CONFIG] = {starting, "WCNSS IRIS reset timed out", 0},
    [WB_IRIS_XO] = {starting, "WCNSS IRIS clock setup timed out", 0},
    [WB_SETTLE] = {starting, 0, 0},
    [WB_AUTH] = {"Wi-Fi: authenticating firmware", 0, 0},
    /* Vendor subsystem_restart.c::wait_for_err_ready allows ten seconds. */
    [WB_READY_WAIT] = {"Wi-Fi: waiting for radio ready", "WCNSS ready notification timed out",
                       10000000},
    [WB_CONTROL] = {"Wi-Fi: sending board calibration", "WCNSS control startup timed out",
                    30000000},
    [WB_RUNNING] = {"Wi-Fi: firmware ready", 0, 0},
};

void wcnss_ring(uint32_t who) { write32(APCS_IPC, who); }

/* Publishes the status and yields, to keep controls responsive between
 * stages without painting each detail. */
static bool progress(struct wcnss_boot *b, const char *message) {
    if (b->status == message) return false;
    b->status = message;
    wifi_setup_progress(message);
    kernel_io_wait();
    return true;
}

static void advance(struct wcnss_boot *b, enum wcnss_state state, uint64_t deadline) {
    b->state = state;
    b->deadline = deadline;
}

static bool clock_running(uintptr_t address) {
    uint32_t value = read32(address);
    /* GCC branch2 also acknowledges an enabled, idle-gated NoC clock with
     * FSM_STATUS_ON (2), even while CLK_OFF is set. Other FSM states wait. */
    return !(value & CLOCK_OFF) || (value & 0x70000000) == 0x20000000;
}

static bool crypto_running(void) {
    return clock_running(CRYPTO_CORE) && clock_running(CRYPTO_AXI) && clock_running(CRYPTO_AHB);
}

/* 80, 100 or 160 MHz from GPLL0. */
static bool crypto_rate(uint32_t config) {
    config &= CRYPTO_CFG_MASK;
    return config == 0x113 || config == 0x10f || config == 0x109;
}

/* Linux's qcom_scm votes for the crypto engine's clocks only around each
 * secure-firmware call (qcom_scm_pas_init_image, _mem_setup, _auth_and_reset,
 * _shutdown) and drops the vote afterwards; the running WCNSS does not use
 * them. SOS2 does not use the crypto engine either. */
static void crypto_clocks(bool on) {
    update32(BRANCH_VOTE, 7, on ? 7 : 0);
    for (unsigned i = 0; on && i < 100000 && !crypto_running(); ++i) {}
}

static enum wcnss_state failed(struct wcnss_boot *b, const char *why) {
    b->error = why;
    if (b->pas_initialized) {
        progress(b, "Wi-Fi: stopping firmware after failure");
        crypto_clocks(true);
        b->stuck = !qcom_scm_pas_stop(QCOM_PAS_WCNSS) && b->authenticated;
        b->authenticated = false;
        b->pas_initialized = false;
    }
    crypto_clocks(false);
    if (b->control.open) smd_close(&b->control.channel);
    b->state = WB_FAILED;
    progress(b, why);
    /* Shared APPS power votes may also sustain display/touch. Do not drop rails
     * without a system power broker. */
    return b->state;
}

static enum wcnss_state secure_failed(struct wcnss_boot *b, const char *fallback) {
    const char *error = qcom_scm_error();
    return failed(b, error ? error : fallback);
}

static enum wcnss_state radio_event(struct wcnss_boot *b, const char *event) {
    stpcpy(stpcpy(stpcpy(stpcpy(b->diagnostic, "WCNSS "), event), ": "),
           b->state == WB_READY_WAIT ? "waiting for radio ready"
           : b->state == WB_CONTROL  ? "sending board calibration"
                                     : "running");
    return failed(b, b->diagnostic);
}

/* The state's time-out, with a value that shows where it stands. */
static enum wcnss_state value_timeout(struct wcnss_boot *b, const char *label, uint32_t value) {
    hex_digits(stpcpy(stpcpy(b->diagnostic, stages[b->state].timeout), label), value, 8);
    return failed(b, b->diagnostic);
}

void wcnss_boot_stop(struct wcnss_boot *b) {
    if (b->state != WB_OFF && b->state != WB_FAILED) failed(b, "wireless stopped");
}

/* ---- its image ---- */

static struct firmware_file lookup(const char *path) {
    const struct runtime_file *f = runtime_file_find(path);
    return f ? (struct firmware_file){runtime_file_data(f), f->size} : (struct firmware_file){0};
}

static struct firmware_file segment(struct firmware_file mdt, const unsigned char *ph,
                                    unsigned index, bool split) {
    unsigned offset = le32(ph + 4), size = le32(ph + 16);
    if (!split && offset <= mdt.size && size <= mdt.size - offset)
        return (struct firmware_file){mdt.data + offset, size};
    char name[] = "/firmware/wcnss/wcnss.b00";
    name[sizeof(name) - 3] = (char)('0' + index / 10);
    name[sizeof(name) - 2] = (char)('0' + index % 10);
    struct firmware_file f = lookup(name);
    if (f.size != size) f.data = 0;
    return f;
}

/* The MDT's segments and its authentication metadata. Never writes firmware
 * RAM or invokes the secure monitor. Only relocatable ELF32/ARM MDT images
 * with intact metadata qualify. */
static bool prepare_image(struct wcnss_boot *b) {
    struct firmware_file file = lookup("/firmware/wcnss/wcnss.mdt");
    const unsigned char *p = file.data;
    if (!p || file.size < 52 || file.size > MEMORY_BYTES || memcmp(p, "\177ELF\1\1\1", 7) ||
        le16(p + 16) != 2 || le16(p + 18) != 40 || le32(p + 20) != 1 || le32(p + 28) != 52 ||
        le16(p + 40) != 52 || le16(p + 42) != 32)
        return false;
    unsigned count = le16(p + 44), header_size = 52 + count * 32, hash_index = 0, hashes = 0;
    if (count < 2 || count > sizeof(b->segments) / sizeof(*b->segments) || header_size > file.size)
        return false;
    const unsigned char *first = p + 52;
    unsigned auth_header = le32(first + 16);
    if (le32(first) == 1 || le32(first + 4) || auth_header < header_size || auth_header > file.size)
        return false;
    uint32_t low = UINT32_MAX, high = 0, entry = le32(p + 24);
    bool entry_loaded = false, split = false;
    for (unsigned i = 1; i < count; ++i) {
        const unsigned char *ph = p + 52 + i * 32;
        uint32_t flags = le32(ph + 24), address = le32(ph + 12), bytes = le32(ph + 16),
                 size = le32(ph + 20), offset = le32(ph + 4);
        if ((flags & 0x07000000) == 0x02000000) {
            hash_index = i;
            ++hashes;
            continue;
        }
        if (le32(ph) != 1 || !size) continue;
        /* Stock relocates only flagged segments. SOS2 owns one relocation
         * arena, so fixed or mixed images cannot be loaded safely here. */
        if (!(flags & 0x08000000) || bytes > size || address > UINT32_MAX - size ||
            address + size > UINT32_MAX - 4095)
            return false;
        if (address < low) low = address;
        uint32_t end = (address + size + 4095) & ~4095u;
        if (end > high) high = end;
        entry_loaded |= entry >= address && entry < address + size;
        if (bytes && (offset > file.size || bytes > file.size - offset)) split = true;
    }
    if (hashes != 1 || !entry_loaded || low == UINT32_MAX || (low & 4095) || high <= low ||
        high - low > MEMORY_BYTES)
        return false;
    const unsigned char *hp = p + 52 + hash_index * 32;
    unsigned hash_size = le32(hp + 16);
    if (!hash_size || auth_header > METADATA_BYTES || hash_size > METADATA_BYTES - auth_header)
        return false;
    struct firmware_file hash;
    if ((uint64_t)auth_header + hash_size == file.size)
        hash = (struct firmware_file){p + auth_header, hash_size};
    else hash = segment(file, hp, hash_index, false);
    if (!hash.data) return false;
    b->span = high - low;
    for (unsigned i = 1; i < count; ++i) {
        const unsigned char *ph = p + 52 + i * 32;
        uint32_t size = le32(ph + 20), bytes = le32(ph + 16), offset = le32(ph + 12) - low;
        if (i == hash_index || le32(ph) != 1 || !size) continue;
        struct firmware_file data = {0};
        if (bytes) data = segment(file, ph, i, split);
        if (bytes && !data.data) return false;
        for (unsigned j = 0; j < b->segment_count; ++j) {
            const struct wcnss_segment *s = &b->segments[j];
            if (offset < s->offset + s->memory && s->offset < offset + size) return false;
        }
        b->segments[b->segment_count++] = (struct wcnss_segment){data.data, offset, bytes, size};
    }
    memcpy(metadata, p, auth_header);
    memcpy(metadata + auth_header, hash.data, hash_size);
    return true;
}

const char *wcnss_boot_begin(struct wcnss_boot *b) {
    if (b->stuck) /* Its memory is still the firmware's. */
        return b->error = "WCNSS firmware did not stop; reboot required";
    /* The power controller keeps its votes and its channel, whose messages
     * go on counting: a late answer to the last run answers nothing here. */
    struct smd_channel power = b->rpm.channel;
    *b = (struct wcnss_boot){.state = WB_FAILED,
                             .rpm = {.channel = power,
                                     .open = b->rpm.open && !power.failed,
                                     .sequence = b->rpm.sequence},
                             .clock_scaling = b->clock_scaling,
                             .again = b->state != WB_OFF};
    if (!prepare_image(b)) return b->error = "missing or invalid relocatable WCNSS firmware";
    b->nv = lookup("/firmware/wcnss/WCNSS_qcom_wlan_nv.bin");
    if (!b->nv.data || b->nv.size < 5 || b->nv.size > 1024 * 1024)
        return b->error = "matching board NV data required";
    /* The stock Redmi 2 driver omits the file's validity bitmap from both
     * WCNSS_CTRL and WLAN_CTRL uploads. Keep the packaged file unchanged. */
    b->nv.data += 4;
    b->nv.size -= 4;
    b->state = WB_SCM;
    return 0;
}

/* ---- shared memory ---- */

static void ring(void *who) { wcnss_ring((uint32_t)(uintptr_t)who); }

int wcnss_open_channel(struct wcnss_boot *b, struct smd_channel *c, unsigned peer, const char *name,
                       uint64_t now) {
    struct smem_item info, fifo;
    enum smem_status found = smem_find_channel(peer, name, &info, &fifo);
    /* Preserve the exact failed validation before another lookup or PAS
     * cleanup can overwrite the shared-memory driver's diagnostic. */
    if (found == SMEM_INVALID) stpcpy(b->diagnostic, smem_error());
    if (found != SMEM_FOUND) return found == SMEM_INVALID ? SMEM_INVALID : 0;
    bool rpm = peer == SMEM_HOST_RPM;
    uint32_t local = shared_get(info.data), remote = shared_get(info.data + info.size / 2);
    /* The last run's: this one's firmware has not opened it yet. */
    if (!rpm && b->again && !remote) return 0;
    void *who = (void *)(uintptr_t)(rpm ? RING_RPM : RING_WCNSS);
    if ((rpm && smd_adopt_idle(c, info.data, info.size, fifo.data, fifo.size, ring, who)) ||
        smd_open(c, info.data, info.size, fifo.data, fifo.size, ring, who, now))
        return 1;
    /* Layout discovery succeeded. Distinguish an inherited channel that
     * cannot be safely attached from a malformed SMEM heap/table. */
    char *p = stpcpy(stpcpy(b->diagnostic, rpm ? "RPM" : "WCNSS"), " channel attach: states=");
    hex_digits(stpcpy(hex_digits(p, local, 8), "/"), remote, 8);
    return -2;
}

/* What the last run's firmware left in shared memory, cleared while it is
 * off, so that only the new run's news counts: its notifications, and its
 * ends of the two channels closed, as stock's smd_channel_reset closes them. */
static enum smem_status forget_run(void) {
    static const char *const channels[] = {"WCNSS_CTRL", "WLAN_CTRL"};
    struct smem_item item, fifo;
    enum smem_status found = smem_find(SMEM_HOST_WCNSS, SMP2P_WCNSS_TO_APPS, &item);
    if (found == SMEM_FOUND)
        for (unsigned i = 0; i < item.size; ++i) item.data[i] = 0;
    for (unsigned i = 0; i < 2 && (found == SMEM_FOUND || found == SMEM_ABSENT); ++i) {
        enum smem_status channel = smem_find_channel(SMEM_HOST_WCNSS, channels[i], &item, &fifo);
        if (channel == SMEM_FOUND) shared_put(item.data + item.size / 2, 0);
        else if (channel == SMEM_INVALID) found = SMEM_INVALID;
    }
    return found;
}

static int signals(struct wcnss_boot *b, uint32_t *value) {
    struct smem_item in;
    enum smem_status result = smem_find(SMEM_HOST_WCNSS, SMP2P_WCNSS_TO_APPS, &in);
    if (result == SMEM_BUSY) return NOTIFY_BUSY;
    if (result != SMEM_FOUND) return result;
    if (in.size < 20) return -1;
    volatile unsigned char *p = in.data, *own = b->smp_out;
    /* The remote allocates this item before publishing its header. Version is
     * written last; a zero version is not a corrupt packet during first boot. */
    uint32_t version = shared_get(p + 4);
    if (!(version & 255)) return b->smp_seen ? -1 : NOTIFY_UNPUBLISHED;
    uint32_t hosts = shared_get(p + 8), total = shared_get(p + 12) & 65535;
    if (shared_get(p) != 0x504d5324 || hosts != 4) return -1;
    uint32_t negotiated = 1 | ((version & 255) == 1 ? (version & 256) : 256);
    uint32_t offered = shared_get(own + 4);
    if (b->smp_seen && version != offered) return -1;
    if (!b->smp_seen && offered != negotiated) {
        shared_put(own + 4, negotiated);
        wcnss_ring(RING_SMP2P);
    }
    /* As in vendor smp2p_do_negotiation, publish our supported offer and wait
     * for the peer to agree before using entries or restart flags. */
    if (version != negotiated) return NOTIFY_NEGOTIATING;
    b->smp_seen = true;
    /* The remote need not allocate our 16-entry layout. Stock scans total
     * capacity (including holes), clamped to complete entries in the item. */
    unsigned entries = total;
    if (entries > (in.size - 20) / 20) entries = (in.size - 20) / 20;
    bool found = false;
    uint32_t flags = shared_get(p + 16);
    for (unsigned i = 0; i < entries && !found; ++i) {
        char name[16];
        for (unsigned j = 0; j < 16; ++j) name[j] = (char)p[20 + i * 20 + j];
        found = !memcmp(name, "slave-kernel", sizeof("slave-kernel"));
        if (found) *value = shared_get(p + 36 + i * 20);
    }
    /* Restart acknowledgement depends on the negotiated header, even before
     * the remote has published entries. Do not make its progress depend on us. */
    if (version & 256) {
        uint32_t out_flags = shared_get(own + 16), ack = (flags & 1) << 1;
        if ((out_flags & 2) != ack) {
            shared_put(own + 16, (out_flags & ~2u) | ack);
            wcnss_ring(RING_SMP2P);
        }
    }
    return found ? NOTIFY_VALID : total ? NOTIFY_NO_ENTRY : NOTIFY_UNPUBLISHED;
}

/* ---- the control channel ---- */

enum {
    VERSION_REQUEST = 0x01000000,
    VERSION_RESPONSE = 0x01000001,
    NV_REQUEST = 0x01000002,
    NV_RESPONSE = 0x01000003,
    BOOT_COMPLETE = 0x0100000c,
    FRAGMENT = 3072
};

static int control_failed(struct wcnss_boot *b, const char *why) {
    smd_close(&b->control.channel);
    b->error = why;
    return -1;
}

/* Up to eight receives or one send of WCNSS_CTRL's start: its state, which
 * is CONTROL_READY once the firmware has accepted the board's NV data, or -1
 * with b->error. */
static int control_poll(struct wcnss_boot *b, uint64_t now) {
    struct wcnss_control *c = &b->control;
    int result = smd_poll(&c->channel, now);
    if (result < 0) return control_failed(b, "WCNSS control link lost");
    if (result == SMD_AGAIN) return c->state; /* SMD owns its opening deadline. */
    if (!c->deadline) c->deadline = now + 10000000;
    /* Cold-boot completion is unsolicited: it may precede the NV response,
     * arrive between fragments, or follow an acknowledgement that needed no wait. */
    bool notification = false;
    /* Look past queued indications for the reply before checking its deadline.
     * The fixed receive budget also bounds an unsolicited-notification flood. */
    for (unsigned budget = 0; budget < 8; ++budget) {
        unsigned size;
        result = smd_receive(&c->channel, c->packet, sizeof(c->packet), &size, now);
        if (result < 0) return control_failed(b, "WCNSS control receive failed");
        if (result == SMD_AGAIN) break;
        if (size < 8 || le32(c->packet + 4) != size)
            return control_failed(b, "malformed WCNSS control reply");
        uint32_t type = le32(c->packet);
        if (type == BOOT_COMPLETE && size == 8) {
            c->cold_boot_done = true;
            if (c->state == BOOT_WAIT) return c->state = CONTROL_READY;
            notification = true;
            continue;
        }
        if (c->state == VERSION_WAIT && type == VERSION_RESPONSE && size == 12) {
            c->state = NV_SEND;
            c->deadline = now + 30000000;
        } else if (c->state == NV_WAIT && type == NV_RESPONSE && size == 9) {
            unsigned status = c->packet[8];
            if (status != 1 && status != 2) return control_failed(b, "WCNSS board data rejected");
            c->state = status == 1 || c->cold_boot_done ? CONTROL_READY : BOOT_WAIT;
            c->deadline = now + 10000000;
        } else return control_failed(b, "unexpected WCNSS control reply");
        return c->state;
    }
    if (c->state != CONTROL_READY && now >= c->deadline)
        return control_failed(b, c->state == BOOT_WAIT      ? "WCNSS calibration timed out"
                                 : c->state <= VERSION_WAIT ? "WCNSS version query timed out"
                                                            : "WCNSS board-data upload timed out");
    if (notification) return c->state;
    if (c->state == VERSION_SEND) {
        put32(c->packet, VERSION_REQUEST);
        put32(c->packet + 4, 8);
        result = smd_send(&c->channel, c->packet, 8, now);
        if (result < 0) return control_failed(b, "WCNSS version query send failed");
        if (result == SMD_OK) {
            c->state = VERSION_WAIT;
            c->deadline = now + 10000000;
        }
    } else if (c->state == NV_SEND) {
        unsigned bytes = b->nv.size - c->sent;
        if (bytes > FRAGMENT) bytes = FRAGMENT;
        put32(c->packet, NV_REQUEST);
        put32(c->packet + 4, bytes + 16);
        put16(c->packet + 8, c->sequence);
        put16(c->packet + 10, c->sent + bytes == b->nv.size);
        put32(c->packet + 12, bytes);
        memcpy(c->packet + 16, b->nv.data + c->sent, bytes);
        result = smd_send(&c->channel, c->packet, bytes + 16, now);
        if (result < 0) return control_failed(b, "WCNSS board-data send failed");
        if (result == SMD_OK) {
            c->sent += bytes;
            ++c->sequence;
            c->deadline = now + 30000000; /* Only an accepted fragment renews the send wait. */
            if (c->sent == b->nv.size) {
                c->state = NV_WAIT;
                c->deadline = now + 5000000;
            }
        }
    }
    return c->state;
}

/* ---- the start, step by step ---- */

/* The radio chip's last command done; past its time, a failure. */
static bool iris_done(struct wcnss_boot *b, uint32_t busy, uint64_t now) {
    uint32_t pmu = read32(PMU);
    if ((pmu & busy) && now >= b->deadline) value_timeout(b, " PMU=", pmu);
    return !(pmu & busy);
}

/* The next 64 KiB of the image: bounded by the validated span, so that time
 * spent servicing the UI is not a fault. */
static void copy_image(struct wcnss_boot *b) {
    unsigned count = b->span - b->copied;
    if (count > 65536) count = 65536;
    memset(memory + b->copied, 0, count);
    for (unsigned i = 0; i < b->segment_count; ++i) {
        const struct wcnss_segment *s = &b->segments[i];
        unsigned start = s->offset > b->copied ? s->offset : b->copied, end = s->offset + s->size;
        if (end > b->copied + count) end = b->copied + count;
        if (start < end) memcpy(memory + start, s->data + start - s->offset, end - start);
    }
    b->copied += count;
}

/* This processor's notifications published, then the radio chip's pins and
 * its first reset. */
static void start_radio(struct wcnss_boot *b, uint64_t now) {
    volatile unsigned char *own = b->smp_out;
    for (unsigned i = 0; i < SMP2P_BYTES; ++i) own[i] = 0;
    shared_put(own, 0x504d5324);
    shared_put(own + 8, 4u << 16);
    shared_put(own + 12, (1u << 16) | 16);
    for (unsigned i = 0; i < 13; ++i) own[20 + i] = (unsigned char)"master-kernel"[i];
    shared_put(own + 4, 0x101);
    wcnss_ring(RING_SMP2P);
    /* MSM8916 WCSS five-wire pins: function 1, 6 mA, pull-up. */
    for (unsigned pin = 40; pin <= 44; ++pin) write32(REDMI2_PIN(pin), 2 << 6 | 1 << 2 | 3);
    update32(SPARE, 1u << 25, 1u << 25);
    write32(PMU, 0);
    write32(PMU, IRIS_BASE);
    write32(PMU, IRIS_BASE | IRIS_RESET);
    advance(b, WB_IRIS_RESET, now + 100000);
}

/* The firmware's ready flag did not come. */
static enum wcnss_state ready_timeout(struct wcnss_boot *b, int notification, uint32_t value) {
    static const char *const reasons[] = {
        [NOTIFY_UNPUBLISHED] = "WCNSS ready timeout: header unpublished",
        [NOTIFY_NO_ENTRY] = "WCNSS ready timeout: slave-kernel missing",
        [NOTIFY_BUSY] = "WCNSS ready timeout: shared-memory lock busy",
        [NOTIFY_NEGOTIATING] = "WCNSS ready timeout: negotiation incomplete",
    };
    if (notification == NOTIFY_VALID) return value_timeout(b, " state=", value);
    if (notification != NOTIFY_ABSENT) return failed(b, reasons[notification]);
    /* Stock wcnss_wlan.c reads these common PMU registers in its boot-failure
     * dump, before touching/gating WLAN clocks. Snapshot before PAS shutdown;
     * do not reset or power-cycle the radio to obtain diagnostics. */
    uint32_t csr = read32(COM_CSR), reset = read32(SOFT_RESET);
    char *p = stpcpy(b->diagnostic, "WCNSS ready timeout: no item CSR=");
    hex_digits(stpcpy(hex_digits(p, csr, 8), " RST="), reset, 8);
    return failed(b, b->diagnostic);
}

enum wcnss_state wcnss_boot_poll(struct wcnss_boot *b, uint64_t now) {
    if (b->state == WB_FAILED || b->state == WB_OFF) return b->state;
    uint32_t notification_value = 0;
    int notification = NOTIFY_ABSENT;
    if (b->authenticated) {
        uint32_t pending = read32(WDOG_PENDING);
        if (pending != UINT32_MAX) {
            if (!(pending & WDOG_BIT)) b->watchdog_clear_seen = true;
            else if (b->watchdog_clear_seen) return radio_event(b, "watchdog");
        }
        notification = signals(b, &notification_value);
        if (notification < 0) return failed(b, "WCNSS notification layout invalid");
        if (notification == NOTIFY_VALID && (notification_value & 1))
            return radio_event(b, "fatal notification");
    }
    /* Publishing can yield for a slow scanout. Resume hardware work on a new
     * poll with a fresh timestamp, never arm a deadline from before that yield. */
    if (progress(b, stages[b->state].status)) return b->state;
    /* Calibration owns its per-request budgets once its channel is open; no
     * outer timer can discard its completed reply. */
    if (!b->deadline && !b->control.open && stages[b->state].wait)
        b->deadline = now + stages[b->state].wait;
    enum wcnss_state before = b->state;
    int result;
    switch (b->state) {
        case WB_SCM:
            if (!qcom_scm_init()) return secure_failed(b, "secure firmware query failed");
            advance(b, WB_RPM, 0);
            break;
        case WB_RPM:
            if (!b->rpm.open) {
                result = wcnss_open_channel(b, &b->rpm.channel, SMEM_HOST_RPM, "rpm_requests", now);
                if (result < 0) return failed(b, b->diagnostic);
                if (!result) break;
                b->rpm = (struct rpm){.channel = b->rpm.channel, .open = true};
            }
            advance(b, WB_POWER, 0);
            break;
        case WB_POWER:
            /* Opening belongs to SMD; a late open acknowledgement must not
             * consume the first vote's transmit-space budget. */
            result = b->rpm.pending || b->rpm.room_by ? 1 : smd_poll(&b->rpm.channel, now);
            if (result < 0) return failed(b, "RPM power/clock transport failed");
            if (!result) break;
            result = rpm_start_votes(&b->rpm, now);
            if (result < 0) return failed(b, b->rpm.error);
            if (!result) break;
            b->clock_scaling = true;
            advance(b, WB_CLOCKS, 0);
            break;
        case WB_CLOCKS:
            /* The stock WCNSS platform driver enables this shared QoS gate before
             * starting Pronto. It is a simple gate, with no branch-halt polling. */
            if (!set_bits(SNOC_QOSGEN, 1, 1)) return failed(b, "WCNSS bus clock enable refused");
            /* PAS uses the crypto engine even though SOS2 does not access it.
             * Vote for the inherited 800 MHz GPLL0, never reprogram the shared PLL.
             * These APPS vote registers also serve touch/storage: preserve all bits. */
            if (!set_bits(PLL_VOTE, 1, 1)) return failed(b, "WCNSS crypto PLL vote refused");
            advance(b, WB_CLOCK_PLL, now + 1000000);
            break;
        case WB_CLOCK_PLL: {
            if (!(read32(GPLL0_STATUS) & GPLL0_ACTIVE)) break;
            uint32_t cmd = read32(CRYPTO_CMD);
            if (cmd & 1) break; /* Do not overwrite a loader's pending update. */
            uint32_t cfg = read32(CRYPTO_CFG);
            /* Keep a usable inherited rate. Otherwise use the board's 80 MHz
             * (GPLL0 / 10), but never retune an active crypto core. */
            if (!crypto_rate(cfg)) {
                if (clock_running(CRYPTO_CORE))
                    return failed(b, "WCNSS active crypto clock unsupported");
                write32(CRYPTO_CFG, (cfg & ~CRYPTO_CFG_MASK) | 0x113);
                write32(CRYPTO_CMD, cmd | 1);
            }
            advance(b, WB_CLOCK_UPDATE, now + 1000000);
            break;
        }
        case WB_CLOCK_UPDATE:
            if (read32(CRYPTO_CMD) & 1) break;
            if (!crypto_rate(read32(CRYPTO_CFG)))
                return failed(b, "WCNSS crypto clock configuration refused");
            if (!set_bits(BRANCH_VOTE, 7, 7))
                return failed(b, "WCNSS crypto bus clock votes refused");
            advance(b, WB_CLOCK_READY, now + 1000000);
            break;
        case WB_CLOCK_READY:
            if (!crypto_running()) break;
            if (!(read32(GPLL0_STATUS) & GPLL0_ACTIVE))
                return failed(b, "WCNSS crypto PLL lost lock");
            advance(b, WB_METADATA, 0);
            break;
        case WB_METADATA:
            if (!qcom_scm_pas_init(QCOM_PAS_WCNSS, (uintptr_t)metadata))
                return secure_failed(b, "WCNSS metadata rejected");
            b->pas_initialized = true;
            advance(b, WB_MEMORY, 0);
            break;
        case WB_MEMORY:
            if (!qcom_scm_pas_memory(QCOM_PAS_WCNSS, (uintptr_t)memory, b->span))
                return secure_failed(b, "WCNSS relocation rejected");
            advance(b, WB_COPY, 0);
            break;
        case WB_COPY:
            copy_image(b);
            if (b->copied == b->span) advance(b, WB_SMP2P, 0);
            break;
        case WB_SMP2P: {
            enum smem_status done = b->again ? forget_run() : SMEM_FOUND;
            if (done == SMEM_INVALID) return failed(b, "WCNSS shared memory invalid");
            if (done == SMEM_BUSY) break;
            struct smem_item own;
            done = smem_allocate(SMEM_HOST_WCNSS, SMP2P_APPS_TO_WCNSS, SMP2P_BYTES, &own);
            if (done == SMEM_INVALID) return failed(b, "WCNSS notification allocation failed");
            if (done == SMEM_BUSY) break;
            b->smp_out = own.data;
            start_radio(b, now);
            break;
        }
        case WB_IRIS_RESET: {
            if (!iris_done(b, IRIS_RESET_BUSY, now)) return b->state;
            write32(PMU, IRIS_BASE);
            /* Preserve the read-port's low control bits, as the vendor does;
             * bits 31:16 are the returned chip ID, not a command to replay. */
            uint32_t select = read32(IRIS_READ) & 0xffff;
            write32(IRIS_READ, select | 4);
            write32(PMU, IRIS_BASE | IRIS_READ_START);
            ++b->iris_attempts;
            advance(b, WB_IRIS_READ, now + 100000);
            break;
        }
        case WB_IRIS_READ: {
            if (!iris_done(b, IRIS_READ_BUSY, now)) return b->state;
            uint32_t id = read32(IRIS_READ);
            write32(PMU, IRIS_BASE); /* Drop READ before resetting. */
            bool supported = id >> 16 == 0x5111 || id >> 16 == 0x5112; /* WCN3620/A, 19.2 MHz */
            if (!supported && b->iris_attempts == IRIS_ATTEMPTS) {
                hex_digits(stpcpy(b->diagnostic, "WCN3620 not detected: IRIS="), id, 8);
                return failed(b, b->diagnostic);
            }
            /* Never start firmware with an unverified or different RF chip. The
             * second reset also follows stock's successful identification path. */
            write32(PMU, IRIS_BASE | IRIS_RESET);
            advance(b, supported ? WB_IRIS_CONFIG : WB_IRIS_RESET, now + 100000);
            break;
        }
        case WB_IRIS_CONFIG:
            if (!iris_done(b, IRIS_RESET_BUSY, now)) return b->state;
            write32(PMU, IRIS_BASE);
            write32(PMU, IRIS_BASE | IRIS_XO_START);
            advance(b, WB_IRIS_XO, now + 100000);
            break;
        case WB_IRIS_XO:
            if (!iris_done(b, IRIS_XO_BUSY, now)) return b->state;
            write32(PMU, 0x10);
            advance(b, WB_SETTLE, now + 20000);
            break;
        case WB_SETTLE:
            if (now < b->deadline) break; /* Minimum settling time, not a completion deadline. */
            advance(b, WB_AUTH, 0);
            break;
        case WB_AUTH:
            b->watchdog_clear_seen = !(read32(WDOG_PENDING) & WDOG_BIT);
            if (!qcom_scm_pas_start(QCOM_PAS_WCNSS))
                return secure_failed(b, "WCNSS authentication/start failed");
            b->authenticated = true;
            crypto_clocks(false);
            advance(b, WB_READY_WAIT, 0);
            break;
        case WB_READY_WAIT:
            /* Reuse the result observed above. A second lock attempt can be busy
             * and must not discard an already-observed ready acknowledgement. */
            if (notification == NOTIFY_VALID && (notification_value & 2)) advance(b, WB_CONTROL, 0);
            else if (now >= b->deadline) return ready_timeout(b, notification, notification_value);
            break;
        case WB_CONTROL:
            if (!b->control.open) {
                result = wcnss_open_channel(b, &b->control.channel, SMEM_HOST_WCNSS, "WCNSS_CTRL",
                                            now);
                if (result < 0) return failed(b, b->diagnostic);
                if (!result) break;
                b->control.open = true;
                b->deadline = 0;
                /* A fragment of the NV data must fit its FIFO. */
                if (b->control.channel.size < 4096) return failed(b, "WCNSS board data invalid");
            }
            result = control_poll(b, now);
            if (result < 0) return failed(b, b->error);
            if (result == CONTROL_READY) advance(b, WB_RUNNING, 0);
            break;
        default: /* WB_RUNNING */
            if (control_poll(b, now) != CONTROL_READY) return failed(b, "WCNSS control link lost");
            break;
    }
    /* Read acknowledgements/publications first, including on a late poll.
     * Only an operation that is still pending can time out. */
    if (b->state == before && b->deadline && now >= b->deadline)
        return failed(b, stages[b->state].timeout);
    return b->state;
}
