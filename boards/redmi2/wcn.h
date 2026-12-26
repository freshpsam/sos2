#ifndef SOS2_REDMI2_WCN_H
#define SOS2_REDMI2_WCN_H
#include "qcom/smd.h"
#include "wifi/device.h"

/* The parts of the Redmi 2's Wi-Fi, for one another: the radio of the shared
 * Wi-Fi device (wifi.c), the wireless subsystem's start (wcnss.c), its
 * firmware's messages (hal.c) and frames (dxe.c), the power controller's
 * votes (rpm.c) and the memory shared with both (smem.c). */

/* Interrupts another processor: the RPM (bit 0), or the WCNSS for its
 * channels (17), notifications (18) or state (19). */
enum { RING_RPM = 1 << 0, RING_WCNSS = 1 << 17, RING_SMP2P = 1 << 18, RING_SMSM = 1 << 19 };
void wcnss_ring(uint32_t who);

/* ---- smem.c ---- */

struct smem_item {
    volatile unsigned char *data;
    unsigned size;
};

enum smem_status { SMEM_INVALID = -1, SMEM_ABSENT = 0, SMEM_FOUND = 1, SMEM_BUSY = 2 };

enum { SMEM_HOST_GLOBAL = 0xffff, SMEM_HOST_WCNSS = 4, SMEM_HOST_RPM = 6 };

/* Stock peer-scoped, uncached items: in the APPS/peer partition when present,
 * in the global heap only if no partition exists for that peer. The size to
 * allocate is a multiple of 8. */
enum smem_status smem_find(unsigned peer, unsigned id, struct smem_item *);
enum smem_status smem_allocate(unsigned peer, unsigned id, unsigned size, struct smem_item *);
/* The channel of that name between the peer and this processor. */
enum smem_status smem_find_channel(unsigned peer, const char *name, struct smem_item *info,
                                   struct smem_item *fifo);
/* Why the last operation was SMEM_INVALID: copy it to keep it. */
const char *smem_error(void);

/* ---- rpm.c ---- */

/* A vote on one resource: up to four of its keys, which the RPM applies
 * together, for the active set or for the one it applies while the
 * application processor sleeps with the RPM notified (without one, the
 * active vote holds then too). */
enum { RPM_ACTIVE = 0, RPM_SLEEP = 1 };

struct rpm_vote {
    uint32_t set, type, id, n, keys[4][2];
};

struct rpm {
    struct smd_channel channel;
    const char *error;
    uint32_t sequence;
    unsigned next; /* of the list under way */
    uint64_t answer_by, room_by;
    bool open, pending, failed;
};

/* Sends a list of votes, one list at a time and each vote once the one before
 * is answered: 1 when all are, 0 meanwhile, -1 when one is refused, stays
 * unanswered (it may still be in flight) or finds no room to go for 5 s. */
int rpm_send(struct rpm *, const struct rpm_vote *, unsigned count, uint64_t now);
/* The lists: what starting the WCNSS takes; what of that goes once its
 * firmware runs and requests its power itself; what whole-chip sleep drops,
 * before the rails' own (rails.c). */
int rpm_start_votes(struct rpm *, uint64_t now);
int rpm_release_votes(struct rpm *, uint64_t now);
int rpm_sleep_votes(struct rpm *, uint64_t now);

/* ---- wcnss.c ---- */

enum wcnss_state {
    WB_OFF,
    WB_SCM,
    WB_RPM,
    WB_POWER,
    WB_CLOCKS,
    WB_CLOCK_PLL,
    WB_CLOCK_UPDATE,
    WB_CLOCK_READY,
    WB_METADATA,
    WB_MEMORY,
    WB_COPY,
    WB_SMP2P,
    WB_IRIS_RESET,
    WB_IRIS_READ,
    WB_IRIS_CONFIG,
    WB_IRIS_XO,
    WB_SETTLE,
    WB_AUTH,
    WB_READY_WAIT,
    WB_CONTROL,
    WB_RUNNING,
    WB_FAILED
};

struct firmware_file {
    const unsigned char *data;
    size_t size;
};

struct wcnss_segment {
    const unsigned char *data;
    uint32_t offset, size, memory;
};

/* WCNSS_CTRL, on which the firmware takes the board's calibration. */
struct wcnss_control {
    struct smd_channel channel;
    enum {
        VERSION_SEND,
        VERSION_WAIT,
        NV_SEND,
        NV_WAIT,
        BOOT_WAIT,
        CONTROL_READY,
    } state;
    unsigned sent, sequence;
    uint64_t deadline;
    bool open, cold_boot_done;
    unsigned char packet[16 + 3072];
};

struct wcnss_boot {
    enum wcnss_state state;
    const char *error, *status;
    char diagnostic[64];
    struct rpm rpm;
    struct wcnss_control control;
    struct wcnss_segment segments[32];
    unsigned segment_count, span, copied, iris_attempts;
    struct firmware_file nv; /* the board's calibration, without its validity bitmap */
    volatile unsigned char *smp_out;
    uint64_t deadline;
    bool authenticated, pas_initialized, smp_seen, watchdog_clear_seen;
    bool clock_scaling; /* The bus-clock votes and the RPM's scaling are in. */
    bool again; /* Not the first start: shared memory holds the last run's items. */
    bool stuck; /* The secure firmware did not stop the last run. */
};

/* The first start with *b zeroed; another one after a failure or a stop:
 * NULL, or why there is none. */
const char *wcnss_boot_begin(struct wcnss_boot *);
/* A step, up to WB_RUNNING, or WB_FAILED with b->error. */
enum wcnss_state wcnss_boot_poll(struct wcnss_boot *, uint64_t now);
void wcnss_boot_stop(struct wcnss_boot *);
/* A channel to the RPM or the WCNSS opened: 1, 0 while the peer has not made
 * it, SMEM_INVALID for bad tables, -2 if it cannot be attached; then
 * b->diagnostic says why. */
int wcnss_open_channel(struct wcnss_boot *, struct smd_channel *, unsigned peer, const char *name,
                       uint64_t now);

/* ---- dxe.c ---- */

struct wcn_tx_info {
    unsigned char station, dpu, signature;
    bool data, encrypt;
};

/* The frame DMA, from the firmware's start (HAL up) to a stop or failure,
 * which ends it until the next start. Received frames go to
 * wifi_device_receive. */
bool wcn_dxe_start(void);
bool wcn_dxe_send(const void *frame, unsigned size, const struct wcn_tx_info *, uint64_t now);
bool wcn_dxe_poll(uint64_t now);
bool wcn_dxe_drained(void);
void wcn_dxe_stop(void);

/* ---- hal.c ---- */

/* Firmware power modes, as Linux's wcn36xx drives them: full power, and
 * idle-mode power save (IMPS), the radio off while not associated. */
enum wcn_power { WCN_POWER_FULL, WCN_POWER_IDLE };

struct wcn_hal {
    struct smd_channel *channel;
    struct firmware_file nv;
    unsigned nv_sent, fragment, phase, request, response_size, minimum, expected, tx_size;
    uint64_t deadline, nv_retry_at;
    unsigned nv_restarts;
    bool pending, sent, complete, failed, ready, link_lost, sta_lost, beacon_missed;
    const char *error, *operation;
    char diagnostic[112];
    unsigned char tx[4096], rx[4096], mac[6];
    unsigned char bss, sta, bss_sta, bss_dpu, bss_signature, self, self_dpu, self_signature;
    enum wcn_power power;
    bool power_request;
    uint64_t power_retry;
};

void wcn_hal_start(struct wcn_hal *, struct smd_channel *, struct firmware_file nv,
                   const unsigned char mac[6]);
bool wcn_hal_poll(struct wcn_hal *, uint64_t now);
int wcn_hal_configure(struct wcn_hal *, enum wifi_action, const struct wifi_station *);
bool wcn_hal_send(struct wcn_hal *, const void *frame, unsigned size, bool data, uint64_t now);
/* Moves the firmware toward `want` between other requests. A configuration
 * request first returns it to full power, and nothing is sent with the radio
 * off. A refused entry is retried after 10 s. */
void wcn_hal_power(struct wcn_hal *, enum wcn_power want, uint64_t now);

/* ---- rails.c ---- */

/* The PMIC rails standby leaves idle in forced high power (PM8916 S3, S4,
 * L5, L6, L8, L11-L13, L16, L17), read through the SPMI arbiter; nothing is
 * written. Each gets votes for the sleep set: on at the same voltage, no
 * load, no forced mode, so the RPM can lower it while the chip sleeps; L17
 * instead goes off then, if the panel is held in reset
 * (redmi2_display_reset_held) when they are listed. Awake they stay as they
 * are (restated as they are for the active set first, unless Wi-Fi's votes
 * or the rails they feed hold them). They go out after Wi-Fi's own sleep
 * votes (rpm.c), which lists them then, once a boot. */
unsigned redmi2_rails_votes(const struct rpm_vote **);
#endif
