/* The network device over a board's Wi-Fi radio (kernel/wifi/device.h).
 * The station's frames and steps, the scan list and the desktop's Wi-Fi setup
 * are the same on every board; the board's struct wifi_radio starts the
 * hardware and runs it. */
#include "device.h"
#include "net/network.h"
#include "platform.h"
#include "system/entropy.h"
#include "process/kernel_io.h"
#include "port.h"
#include <string.h>

static const struct wifi_radio *radio;
static struct wifi_device_view state;
static struct wifi_station station;
static struct wifi_profile profile;
static bool station_started, linked, servicing;
static bool restart_requested, survey_requested, survey_resume;
static volatile bool standby_wanted;
static unsigned request_id, running_id, network_count, scan_generation;
static struct wifi_network networks[WIFI_NETWORK_MAX];
static bool scan_truncated;
static struct net_device *network_device;
static const char *failure_reason;
/* The next service step, or the next start of a failed radio. */
static uint64_t next_service;

/* A failed radio starts again: after 2 s, then each time after twice as long,
 * and after five failures in a row only for a scan or a chosen network. A
 * radio that ran for two minutes ends the row. */
enum { RESTART_US = 2000000, RESTARTS = 5, STEADY_US = 120000000 };
static unsigned failures;
static uint64_t started_at;

/* Frames from the radio's worker to lwIP on the main loop. A radio poll
 * delivers a whole aggregate at once, up to 64 frames, before lwIP runs:
 * a shorter queue drops the rest, and TCP then resends whole windows. */
enum { RECEIVE_QUEUE = 256 };

static struct {
    unsigned size;
    unsigned char data[1514];
} received[RECEIVE_QUEUE] CPU_PRIVATE;

static unsigned receive_head, receive_count;

void wifi_device_fail(const char *why) {
    if (state.failed) return;
    state.failed = true;
    linked = false;
    state.stopping = state.enabled;
    failure_reason = why;
    /* Teardown runs on the serialized worker after any suspended crypto
     * operation returns, never from a main-loop network callback. */
}

static bool online(void) { return state.enabled && !state.failed && radio->ready(); }

static bool link(void) { return online() && !restart_requested && station.state == WIFI_ONLINE; }

static void stop(void) { wifi_device_fail("network stopped"); }

static bool send_frame(const void *data, unsigned size) {
    return !servicing && link() && wifi_station_send(&station, data, size);
}

void wifi_device_deliver(const void *data, unsigned size) {
    if (size > 1514 || receive_count == RECEIVE_QUEUE) return;
    unsigned at = (receive_head + receive_count) % RECEIVE_QUEUE;
    memcpy(received[at].data, data, size);
    received[at].size = size;
    ++receive_count;
}

void wifi_device_receive(const unsigned char *frame, unsigned size,
                         const struct wifi_rx_status *status) {
    wifi_station_receive(&station, frame, size, status, time_us());
}

void wifi_device_discovered(const struct wifi_network *network) {
    for (unsigned i = 0; i < network_count; ++i)
        if (networks[i].ssid_length == network->ssid_length &&
            networks[i].modes == network->modes &&
            !memcmp(networks[i].ssid, network->ssid, network->ssid_length))
            return;
    if (network_count < WIFI_NETWORK_MAX) networks[network_count++] = *network;
    else scan_truncated = true;
}

int wifi_device_secret_random(unsigned char *out, size_t size) {
    if (entropy_read_now(out, size) != size) return -1;
    kernel_io_wait();
    return state.failed ? -1 : 0;
}

static void poll(void (*receive)(const void *, unsigned)) {
    /* lwIP stays on the main loop. Only bounded copies cross from the
     * worker, so expensive SAE and entropy work cannot freeze the desktop. */
    while (receive_count) {
        if (link()) receive(received[receive_head].data, received[receive_head].size);
        receive_head = (receive_head + 1) % RECEIVE_QUEUE;
        --receive_count;
    }
}

/* A survey if one is asked for, else the profile's network. */
static bool start_station(void) {
    bool survey = survey_requested;
    survey_requested = false;
    survey_resume = survey && profile.ssid_length;
    if (survey) {
        network_count = 0;
        scan_truncated = false;
        ++scan_generation;
    }
    if (!wifi_station_start(&station, radio, &profile, survey, time_us())) {
        wifi_device_fail("wireless profile unsupported");
        return false;
    }
    station_started = true;
    running_id = request_id;
    restart_requested = false;
    return true;
}

struct wifi_station *wifi_device_station(void) { return &station; }

const unsigned char *wifi_device_mac(void) { return profile.mac; }

bool wifi_device_seed(void) {
    if (entropy_seed()) return true;
    wifi_device_fail("wireless secure randomness unavailable");
    return false;
}

bool wifi_device_begin(void) {
    if (station_started) return true;
    /* Idle until Scan Networks is tapped or a network is chosen; a chosen
     * network still runs its directed scan. */
    if (!restart_requested) return false;
    if (!survey_requested && !profile.ssid_length) {
        restart_requested = false;
        return false;
    }
    return start_station();
}

void wifi_device_poll(void) {
    if (restart_requested) {
        if (station.state == WIFI_BACKOFF || station.state == WIFI_IDLE) {
            /* The old station and BSS are deleted and the radio drained
             * before any profile or authentication state changes. */
            if (!survey_requested && !profile.ssid_length) {
                /* Forgotten, or failed with no saved network: the station's
                 * copy of the old key goes too. */
                wipe(&station.profile, sizeof(station.profile));
                restart_requested = survey_resume = station_started = false;
                station.state = WIFI_IDLE;
                return;
            }
            if (!start_station()) return;
        } else wifi_station_reconnect(&station, "network selection changed", time_us());
    } else if (station.survey && station.state == WIFI_IDLE && survey_resume) {
        if (!start_station()) return;
    }
    wifi_station_standby(&station, standby_wanted, time_us());
    wifi_station_poll(&station, time_us());
    if (station.state == WIFI_FAILED) {
        wifi_device_fail(station.error);
        return;
    }
    bool joined = link();
    if (linked && !joined) receive_head = receive_count = 0;
    linked = joined;
}

bool wifi_device_quiet(void) {
    return standby_wanted && !restart_requested && !survey_requested && radio->drained() &&
           (!station_started || ((station.state == WIFI_IDLE || station.state == WIFI_BACKOFF) &&
                                 !station.configuring));
}

bool wifi_device_unused(void) {
    return !restart_requested && !survey_requested &&
           (!station_started || (station.survey && station.state == WIFI_IDLE && !survey_resume));
}

static bool start_radio(const unsigned char mac[6]) {
    if (state.enabled || state.failed || !mac_valid(mac)) return false;
    memcpy(profile.mac, mac, 6);
    memcpy(network_device->mac, mac, 6);
    const char *why = radio->start();
    if (why) {
        failure_reason = why;
        return false;
    }
    state.enabled = true;
    started_at = time_us();
    return true;
}

/* The network chosen before the failure, or since, is joined again. */
static void restart_radio(void) {
    state.failed = station_started = false;
    failure_reason = 0;
    restart_requested = true;
    started_at = time_us();
    const char *why = radio->start();
    if (why) wifi_device_fail(why);
}

void wifi_device_returned(void) {
    failures = 0;
    if (state.failed) next_service = 0;
}

static unsigned connect_profile(const struct wifi_profile *next) {
    if (!state.enabled) return 0;
    profile = next ? *next : (struct wifi_profile){0};
    memcpy(profile.mac, network_device->mac, 6);
    if (!++request_id) ++request_id;
    restart_requested = true;
    survey_requested = survey_resume = false;
    next_service = 0;
    receive_head = receive_count = 0;
    return request_id;
}

static void scan_networks(void) {
    if (state.enabled) {
        survey_requested = restart_requested = true;
        next_service = 0;
        receive_head = receive_count = 0;
    }
}

static void snapshot(struct wifi_radio_view *out) {
    /* Every field before the network list, then the networks found. */
    memset(out, 0, offsetof(struct wifi_radio_view, networks));
    out->message = wifi_device_status();
    out->count = network_count;
    out->scan_generation = scan_generation;
    out->scan_truncated = scan_truncated;
    out->request_id = running_id;
    out->startup_pending =
        state.stopping || (state.enabled && !state.failed && !state.startup_complete);
    memcpy(out->networks, networks, network_count * sizeof(*networks));
    if (state.failed) out->state = WIFI_RADIO_FAILED;
    else if (!state.enabled) out->state = WIFI_RADIO_UNAVAILABLE;
    else if (!station_started) out->state = radio->ready() ? WIFI_RADIO_IDLE : WIFI_RADIO_STARTING;
    else if (restart_requested || station.survey)
        out->state = station.state == WIFI_IDLE && !restart_requested ? WIFI_RADIO_IDLE
                                                                      : WIFI_RADIO_SCANNING;
    else if (link()) out->state = WIFI_RADIO_CONNECTED;
    else out->state = WIFI_RADIO_CONNECTING;
    out->attempt_failed = !restart_requested && !station.survey && !station.leaving &&
                          (station.state == WIFI_RECOVER || station.state == WIFI_BACKOFF);
    if (station_started && !station.survey) {
        out->current.ssid_length = station.profile.ssid_length;
        memcpy(out->current.ssid, station.profile.ssid, station.profile.ssid_length);
        out->current.modes = 1u << station.profile.security;
        if (out->state == WIFI_RADIO_CONNECTED) out->current.channel = station.channel;
    }
}

static bool running(void) { return state.enabled && !state.failed; }

/* A failed radio waits out standby. */
static uint64_t next_step(void) {
    return state.enabled && !(state.failed && standby_wanted) ? next_service : UINT64_MAX;
}

static bool service_pending(void) {
    return state.stopping || loop_time_us() >= next_step();
}

static void service(void) {
    if (state.stopping) {
        radio->stop();
        wifi_station_stop(&station, failure_reason);
        /* The port remembers a failure, such as randomness a failed radio refused. */
        wifi_port_reset();
        uint64_t now = time_us();
        if (now - started_at >= STEADY_US) failures = 0;
        next_service = failures < RESTARTS ? now + ((uint64_t)RESTART_US << failures) : UINT64_MAX;
        ++failures;
        state.stopping = false;
        return;
    }
    bool due = time_us() >= next_step();
    if (due && state.failed) restart_radio();
    if (due && running()) {
        servicing = true;
        uint64_t delay = radio->service();
        next_service = time_us() + delay;
        servicing = false;
    }
    /* The network starts once the randomness is seeded: before the desktop shows. */
    if (radio->ready() && !network_startup_pending()) state.startup_complete = true;
}

void wifi_device_init(const struct wifi_radio *r, struct net_device *out) {
    static const struct wifi_setup_ops ops = {
        start_radio,     service_pending,     service, snapshot, scan_networks,
        connect_profile, wifi_auth_derive_key};
    radio = r;
    network_device = out;
    wifi_port_reset();
    *out = (struct net_device){
        .online = online, .link = link, .poll = poll, .send = send_frame, .stop = stop,
        .next_poll = next_step};
    wifi_rsn_pmf(!r->no_pmf);
    wifi_setup_init(&ops);
}

const struct wifi_device_view *wifi_device_view(void) { return &state; }

void wifi_device_standby(bool on) {
    wifi_setup_standby(on);
    standby_wanted = on;
    if (!state.failed) next_service = 0;
}

const char *wifi_device_status(void) {
    if (state.failed) return failure_reason ? failure_reason : "Wi-Fi hardware failed";
    if (!state.enabled) {
        if (failure_reason) return failure_reason;
        if (!entropy_available()) return "Wi-Fi blocked: secure randomness unavailable";
        const char *message = wifi_setup_view()->message;
        return message ? message : "Wi-Fi not started";
    }
    if (!radio->ready()) {
        const char *message = radio->starting ? radio->starting() : 0;
        return message ? message : "Wi-Fi starting";
    }
    if (!station_started) return "Wi-Fi ready";
    if (restart_requested) return "Wi-Fi changing network";
    return wifi_station_status(&station);
}
