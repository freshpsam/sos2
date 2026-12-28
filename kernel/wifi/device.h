#ifndef SOS2_WIFI_DEVICE_H
#define SOS2_WIFI_DEVICE_H
#include "net/net_device.h"
#include "auth.h"

enum wifi_action {
    WIFI_SCAN_INIT,
    WIFI_SCAN_START,
    WIFI_SCAN_END,
    WIFI_SCAN_FINISH,
    WIFI_JOIN,
    WIFI_BSS_ADD,
    WIFI_LINK,
    WIFI_BSS_UPDATE,
    WIFI_STA,
    WIFI_INSTALL_KEY,
    WIFI_LINK_IDLE,
    WIFI_DELETE_STA,
    WIFI_DELETE_BSS
};

enum wifi_state {
    WIFI_OFF,
    WIFI_SCAN_SETUP,
    WIFI_SCAN_CHANNEL,
    WIFI_SCANNING,
    WIFI_SCAN_STOP,
    WIFI_SCAN_DONE,
    WIFI_JOINING,
    WIFI_ADDING,
    WIFI_AUTH,
    WIFI_ASSOC,
    WIFI_LINKING,
    WIFI_UPDATING,
    WIFI_STATION,
    WIFI_HANDSHAKE,
    WIFI_ONLINE,
    WIFI_RECOVER,
    WIFI_BACKOFF,
    WIFI_FAILED,
    WIFI_IDLE
};

/* Protected data is admitted only after radio or host integrity/replay validation.
 * Unmodified BIP frames can instead be verified against the private IGTK.
 * data_offset locates LLC within a received data MPDU. Zero denotes a compact
 * raw 802.11 frame without hardware padding (e.g. a software radio). */
struct wifi_rx_status {
    bool decrypted, management;
    unsigned key_index, data_offset;
};

struct wifi_station {
    struct wifi_profile profile;
    const struct wifi_radio *radio;
    const uint8_t *channels;
    enum wifi_state state;
    const char *error;
    char disconnect_detail[48];
    unsigned char bssid[6], rates[12];
    unsigned channel, scan_index, rate_count, beacon_interval, capabilities, aid, sequence,
        attempts, sweeps;
    uint64_t deadline, last_rx, probe_deadline, probe_next;
    bool found, sent;
    struct wifi_rsn rsn;
    struct wifi_auth *auth;
    const struct wifi_key *install_key;
    enum wifi_action pending_action;
    bool configuring, scan_active, scan_session, joined, bss_live, sta_live, query_active;
    unsigned reconnects, failures, query_attempts, probe_attempts;
    uint64_t query_deadline, query_next, query_cooldown, online_since;
    unsigned char query_id[2];
    uint16_t last_sequence[17];
    bool sequence_seen[17];
    bool survey;
    /* Standby holds reconnection scans; leaving marks a network left for
     * standby, rejoined once it ends without counting a failure. */
    bool standby, leaving;
};

/* For the profile's network, or, as a survey, listing every network once. False
 * for a profile's channel the radio does not scan. */
bool wifi_station_start(struct wifi_station *, const struct wifi_radio *,
                        const struct wifi_profile *, bool survey, uint64_t);
void wifi_station_poll(struct wifi_station *, uint64_t);
void wifi_station_receive(struct wifi_station *, const unsigned char *, unsigned,
                          const struct wifi_rx_status *, uint64_t);
bool wifi_station_send(struct wifi_station *, const void *, unsigned);
void wifi_station_stop(struct wifi_station *, const char *);
void wifi_station_reconnect(struct wifi_station *, const char *, uint64_t);
void wifi_station_beacon_missed(struct wifi_station *, uint64_t);
/* A FullMAC radio's news, for a firmware that authenticates, associates and
 * keeps the link itself (boards/nexus5/wifi.c), in place of the frames a
 * SoftMAC radio would hear: the station's authentication answered (open
 * system), its association done (the network joined), the link lost with
 * the access point's reason, and the network heard while the firmware holds
 * the link. Each acts only in the state such a frame would. */
void wifi_station_authenticated(struct wifi_station *, uint64_t);
void wifi_station_associated(struct wifi_station *, uint64_t);
void wifi_station_disconnected(struct wifi_station *, unsigned reason, uint64_t);
void wifi_station_heard(struct wifi_station *, uint64_t);
/* Set by the radio driver before each poll. Standby leaves the network, as a
 * reconnection does (the station and BSS deleted) but without an error, and
 * holds the rejoin until standby ends; a survey runs to its end. */
void wifi_station_standby(struct wifi_station *, bool standby, uint64_t);
const char *wifi_station_status(const struct wifi_station *);

/* The network device over a board's Wi-Fi radio (kernel/wifi/device.c),
 * on the phones, tablet and PC. The desktop's Wi-Fi setup chooses networks and keeps
 * credentials, the station builds and parses 802.11 and runs WPA2/WPA3, and
 * lwIP stays on the main loop. The radio and the station run on the
 * serialized service worker; only bounded frame copies cross to lwIP. */
struct wifi_radio {
    /* Takes the hardware: NULL, or why Wi-Fi is unavailable. Called again, on
     * the worker, some time after each failure's stop. */
    const char *(*start)(void);
    /* A service step while Wi-Fi runs: the radio brought up, then polled
     * around the station's steps below. Returns the microseconds to the next
     * step. */
    uint64_t (*service)(void);
    /* After a failure, on the worker: the hardware stopped, ready for another
     * start, before the station's state is dropped. */
    void (*stop)(void);
    /* Whether the radio passes frames, which the network waits for. */
    bool (*ready)(void);
    /* The status text while it is not ready; NULL for "Wi-Fi starting". */
    const char *(*starting)(void);
    /* The station's steps into the radio: 0 while pending, 1 once acknowledged,
     * -1 on failure. The radio must bound its send and reply waits; station
     * timers must not override them. */
    int (*configure)(enum wifi_action, const struct wifi_station *, uint64_t now);
    bool (*send)(const void *frame, unsigned size, bool data);
    bool (*drained)(void);
    /* The radio cannot protect management frames (wifi_rsn_pmf). */
    bool no_pmf;
    /* Zero-terminated, for passive scans; NULL for 1-11. */
    const uint8_t *channels;
};

/* Resets the device with this radio and starts the desktop's Wi-Fi setup. */
void wifi_device_init(const struct wifi_radio *, struct net_device *out);

/* The board's radio code, during its service step. */
struct wifi_station *wifi_device_station(void);
const unsigned char *wifi_device_mac(void);
/* Stops the radio, which starts again after a pause (kernel/wifi/device.c). */
void wifi_device_fail(const char *why);
/* Hardware that was missing is back: a failed radio starts at once. */
void wifi_device_returned(void);
/* The kernel's randomness seeded, before a station starts: false when that
 * failed. */
bool wifi_device_seed(void);
/* With no station running, starts the one asked for: false when none runs. */
bool wifi_device_begin(void);
/* A received 802.11 frame for the station. */
void wifi_device_receive(const unsigned char *frame, unsigned size,
                         const struct wifi_rx_status *status);
/* After the radio's own polling: network changes, standby, the station's
 * step, and the link. */
void wifi_device_poll(void);
/* In standby, whether the radio may sleep: the station has left its network
 * or has none, and every data frame has gone. */
bool wifi_device_quiet(void);
/* No selected network, survey or outstanding change needs the radio. */
bool wifi_device_unused(void);

/* The device as the board's other code sees it. enabled: the radio taken,
 * failed or not; failed: until its next start; stopping: a failure's
 * teardown still to run. */
struct wifi_device_view {
    bool enabled, failed, stopping, startup_complete;
};
const struct wifi_device_view *wifi_device_view(void);

/* Standby keeps the station off its network and lets the radio sleep. */
void wifi_device_standby(bool on);
/* The status the Wi-Fi screen and the phone's loading screen show. */
const char *wifi_device_status(void);

/* What the station (kernel/wifi/station.c) has for the device: a frame for
 * lwIP, a network a scan found, and its secure randomness (0, or -1). */
void wifi_device_deliver(const void *frame, unsigned size);
void wifi_device_discovered(const struct wifi_network *);
int wifi_device_secret_random(unsigned char *out, size_t size);
#endif
