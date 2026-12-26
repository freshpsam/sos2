/* Native WCN3620 backend: the radio of the shared Wi-Fi device
 * (kernel/wifi/device.c). Firmware is provisioned offline; the trusted
 * desktop owns network selection and private persistent credentials. */
#include "redmi2.h"
#include "wcn.h"
#include "qcom/io.h"
#include "wifi/device.h"

static struct wcnss_boot boot;
static struct wcn_hal hal;
static struct smd_channel channel;
static bool opened, radio_ready;
static uint64_t channel_deadline;
/* Withdrawing the start-up votes, then whole-chip sleep's: wanted, the first
 * list in, the rails' too. Each 0 while under way, 1 done, -1 given up. */
static int released, sleep_votes_sent, sleep_set_sent;
static bool sleep_set_wanted;

static bool running(void) { return wifi_device_view()->enabled && !wifi_device_view()->failed; }

/* Something to wait 5 s for from its first look on: whether to go on now. */
static bool waited(bool there, uint64_t now, const char *why) {
    if (!channel_deadline) channel_deadline = now + 5000000;
    if (!there && now >= channel_deadline) wifi_device_fail(why);
    if (there) channel_deadline = 0;
    return there;
}

static void radio_poll(void) {
    uint64_t now = time_us();
    if (!opened) {
        int result = wcnss_open_channel(&boot, &channel, SMEM_HOST_WCNSS, "WLAN_CTRL", now);
        if (result < 0) {
            wifi_device_fail(result == SMEM_INVALID ? "WLAN control channel unavailable"
                                                    : "WLAN control channel cannot be attached");
            return;
        }
        if (!waited(result, now, "WLAN control channel unavailable")) return;
        opened = true;
        wcn_hal_start(&hal, &channel, boot.nv, wifi_device_mac());
    }
    if (!wcn_hal_poll(&hal, now)) {
        wifi_device_fail(hal.error);
        return;
    }
    if (!hal.ready || !wifi_device_seed()) return;
    now = time_us();
    if (!radio_ready) {
        /* SMSM discovery gets its own budget after HAL and entropy startup. */
        struct smem_item smsm;
        enum smem_status result = smem_find(SMEM_HOST_GLOBAL, 85, &smsm);
        if (result == SMEM_INVALID || (result == SMEM_FOUND && smsm.size < 32)) {
            wifi_device_fail("invalid SMSM wireless state");
            return;
        }
        if (!waited(result == SMEM_FOUND, now, "SMSM wireless state unavailable")) return;
        shared_put(smsm.data, (shared_get(smsm.data) & ~0x600u) | 0x200);
        wcnss_ring(RING_SMSM);
        if (!wcn_dxe_start()) {
            wifi_device_fail("wireless DMA initialization failed");
            return;
        }
        now = time_us(); /* DXE enable retries can yield through several redraws. */
        radio_ready = true;
    }
    /* The running firmware requests its own power: withdraw the start-up
     * votes, which kept the core rails at their highest voltage, down to
     * what the CPUs need; then what whole-chip sleep drops, and the rails
     * standby leaves idle (rails.c). */
    if (!released) released = rpm_release_votes(&boot.rpm, now);
    if (released && sleep_set_wanted && !sleep_set_sent) {
        if (!sleep_votes_sent) sleep_votes_sent = rpm_sleep_votes(&boot.rpm, now);
        if (sleep_votes_sent > 0) {
            const struct rpm_vote *rails;
            unsigned count = redmi2_rails_votes(&rails);
            sleep_set_sent = rpm_send(&boot.rpm, rails, count, now);
        } else sleep_set_sent = sleep_votes_sent;
    }
    if (!wifi_device_begin()) return;
    struct wifi_station *station = wifi_device_station();
    /* Handle the control hint first: newer queued RX can cancel its probe. */
    if (hal.beacon_missed) {
        hal.beacon_missed = false;
        wifi_station_beacon_missed(station, now);
    }
    if (!wcn_dxe_poll(now)) {
        wifi_device_fail("wireless DMA fault or timeout");
        return;
    }
    now = time_us(); /* Received authentication frames can also yield for crypto. */
    if (hal.link_lost) {
        if (hal.sta_lost) station->sta_live = false;
        hal.link_lost = hal.sta_lost = false;
        wifi_station_reconnect(station, "firmware reported link loss", now);
    }
    wifi_device_poll();
}

void redmi2_wifi_sleep_set(void) { sleep_set_wanted = true; }

bool redmi2_wifi_clock_scaling(void) { return wifi_device_view()->enabled && boot.clock_scaling; }

bool redmi2_wifi_chip_may_sleep(void) {
    return redmi2_wifi_clock_scaling() && !boot.rpm.pending &&
           (wifi_device_view()->failed || sleep_set_sent);
}

bool redmi2_wifi_standby_settled(void) {
    /* The sleep set goes out a request per poll or two, and the answer comes
     * back on one: 20 ms polls meanwhile. A failure's teardown (its secure
     * call among it) runs first, too. */
    const struct wifi_device_view *v = wifi_device_view();
    if (v->stopping) return false;
    bool sending = released && sleep_set_wanted && !sleep_set_sent;
    return !v->enabled || v->failed ||
           (hal.power == WCN_POWER_IDLE && !hal.power_request && !sending);
}

static const char *start(void) {
    opened = radio_ready = false;
    channel_deadline = 0;
    hal = (struct wcn_hal){0};
    released = sleep_votes_sent = sleep_set_sent = 0;
    return wcnss_boot_begin(&boot);
}

static uint64_t service(void) {
    enum wcnss_state state = wcnss_boot_poll(&boot, time_us());
    if (state == WB_FAILED) wifi_device_fail(boot.error);
    if (state == WB_RUNNING && running()) radio_poll();
    /* In standby the radio is off once the station has left its network (no
     * station, choosing a network, or waiting to rejoin), as Linux's wcn36xx
     * enters idle-mode power save for mac80211's idle state; otherwise, and
     * whenever awake, full power. */
    if (state == WB_RUNNING && running() && radio_ready)
        wcn_hal_power(&hal, wifi_device_quiet() ? WCN_POWER_IDLE : WCN_POWER_FULL, time_us());
    return 2000;
}

static void stop(void) {
    wcn_dxe_stop();
    if (opened) smd_close(&channel);
    /* A queued key request may still hold key material. */
    wipe(hal.tx, sizeof(hal.tx));
    wcnss_boot_stop(&boot);
}

static bool ready(void) { return radio_ready; }

static const char *starting(void) {
    if (boot.state != WB_RUNNING) return boot.status ? boot.status : "Wi-Fi: preparing firmware";
    return hal.ready ? 0 : "Wi-Fi firmware configuring";
}

static int configure(enum wifi_action action, const struct wifi_station *s, uint64_t) {
    return wcn_hal_configure(&hal, action, s);
}

static bool send(const void *frame, unsigned size, bool data) {
    return wcn_hal_send(&hal, frame, size, data, time_us());
}

static const struct wifi_radio radio = {.start = start,
                                        .service = service,
                                        .stop = stop,
                                        .ready = ready,
                                        .starting = starting,
                                        .configure = configure,
                                        .send = send,
                                        .drained = wcn_dxe_drained};

void board_network_init(const struct platform_devices *, struct net_device *out) {
    wifi_device_init(&radio, out);
}

void redmi2_wifi_startup_progress(uint32_t *done, uint32_t *total) {
    /* Steps of 100: each WCNSS start state (the firmware copy in between),
     * then the HAL and the radio's DMA. */
    enum { STEPS = WB_RUNNING + 2 };

    const struct wifi_device_view *v = wifi_device_view();
    *total = STEPS * 100;
    *done = v->failed || v->startup_complete ? *total : 0;
    if (*done || !v->enabled) return;
    if (boot.state > WB_RUNNING) *done = WB_RUNNING * 100;
    else *done = (uint32_t)boot.state * 100;
    if (boot.state == WB_COPY) *done += (uint32_t)((uint64_t)boot.copied * 100 / boot.span);
    if (boot.state == WB_RUNNING) *done += (hal.ready ? 100 : 0) + (radio_ready ? 100 : 0);
}
