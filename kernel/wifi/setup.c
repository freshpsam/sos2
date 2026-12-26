#include "setup.h"
#include "net/net_device.h"
#include "storage/fs.h"
#include "system/entropy.h"
#include "desktop/page_host.h"
#include "boot/runtime_files.h"
#include "platform.h"
#include "wire.h"
#include "system/sha256.h"

enum { PROFILE_SIZE = 160, SETTINGS_SIZE = 188 };

enum { COMMAND_NONE, COMMAND_SCAN, COMMAND_CONNECT, COMMAND_FORGET };
static const struct wifi_setup_ops *backend;
static struct wifi_setup_view view;
/* The candidate is the network being tried: saved once it connects. */
static struct wifi_profile saved_profile, candidate;
static unsigned char identity[6];
static unsigned command, candidate_id;
static bool initializing, working, attempting, use_saved;
static uint64_t attempt_deadline;
/* When standby began, 0 while awake: the station waits it out off its
 * network, so a connection attempt's minute stops meanwhile. */
static uint64_t standby_since;

static bool read_profile(struct wifi_profile *p, const unsigned char *b, size_t size) {
    if (size != PROFILE_SIZE || memcmp(b, "SOWF", 4) || b[4] != 2 || !b[5] || b[5] > 32 ||
        b[6] > WIFI_WPA3_SAE || b[7] > 11 || !mac_valid(b + 8) || b[15])
        return false;
    for (unsigned i = 16 + b[5]; i < 48; ++i)
        if (b[i]) return false;
    /* SAE needs its password; WPA2 keeps one beside its PMK unless it was
     * imported as a PMK alone. */
    unsigned password = b[14];
    if (b[6] == WIFI_OPEN && password) return false;
    if (b[6] == WIFI_WPA3_SAE && (!password || password > 63)) return false;
    if (b[6] == WIFI_WPA2_PSK && password && (password < 8 || password > 63)) return false;
    if (memchr(b + 16, 0, b[5]) || memchr(b + 80, 0, password)) return false;
    if (b[6] != WIFI_WPA2_PSK)
        for (unsigned i = 48; i < 80; ++i)
            if (b[i]) return false;
    for (unsigned i = 80 + password; i < PROFILE_SIZE; ++i)
        if (b[i]) return false;
    *p = (struct wifi_profile){
        .ssid_length = b[5], .security = b[6], .channel = b[7], .password_length = password};
    memcpy(p->mac, b + 8, 6);
    memcpy(p->ssid, b + 16, b[5]);
    memcpy(p->pmk, b + 48, 32);
    memcpy(p->password, b + 80, password);
    return true;
}

static void write_profile(const struct wifi_profile *p, unsigned char out[PROFILE_SIZE]) {
    memcpy(out, "SOWF", 4);
    out[4] = 2;
    out[5] = p->ssid_length;
    out[6] = p->security;
    out[7] = p->channel;
    memcpy(out + 8, p->mac, 6);
    out[14] = p->password_length;
    memcpy(out + 16, p->ssid, p->ssid_length);
    memcpy(out + 48, p->pmk, 32);
    memcpy(out + 80, p->password, p->password_length);
}

static bool decode(const unsigned char *data, unsigned n) {
    if (n != SETTINGS_SIZE || memcmp(data, "SOWS", 4) || le32(data + 4) != 1 ||
        le32(data + 8) > 1 || le32(data + 12) || data[22] || data[23] ||
        !mac_valid(data + 16) || le32(data + 184) != crc32_ieee(data, 184))
        return false;
    bool present = le32(data + 8) != 0;
    if (present) {
        if (!read_profile(&saved_profile, data + 24, PROFILE_SIZE) ||
            memcmp(saved_profile.mac, data + 16, 6))
            return false;
    } else
        for (unsigned i = 24; i < 184; ++i)
            if (data[i]) return false;
    memcpy(identity, data + 16, 6);
    view.has_saved = present;
    return true;
}

static bool store_profile(const struct wifi_profile *profile) {
    unsigned char data[SETTINGS_SIZE] = {0};
    memcpy(data, "SOWS", 4);
    put32(data + 4, 1);
    put32(data + 8, profile != 0);
    memcpy(data + 16, identity, 6);
    if (profile) write_profile(profile, data + 24);
    put32(data + 184, crc32_ieee(data, 184));
    int result = fs_settings_write(FS_SETTING_WIFI, data, sizeof(data));
    wipe(data, sizeof(data));
    return result == 0;
}

static struct wifi_network profile_name(const struct wifi_profile *p) {
    struct wifi_network name = {
        .ssid_length = p->ssid_length, .modes = 1u << p->security, .channel = p->channel};
    memcpy(name.ssid, p->ssid, p->ssid_length);
    return name;
}

void wifi_setup_init(const struct wifi_setup_ops *ops) {
    backend = ops;
    initializing = view.available = view.busy = true;
    view.radio.state = WIFI_RADIO_STARTING;
    view.message = "Loading Wi-Fi settings";
}

const struct wifi_setup_view *wifi_setup_view(void) {
    if (!backend) view.message = "Wi-Fi hardware unavailable";
    return &view;
}

unsigned wifi_setup_saved_password(char *out) {
    unsigned n = view.has_saved ? saved_profile.password_length : 0;
    if (out && n) memcpy(out, saved_profile.password, n);
    return n;
}

void wifi_setup_progress(const char *message) { view.radio.message = message; }

static bool queue(unsigned next) {
    if (!view.available || initializing || working || command != COMMAND_NONE) return false;
    command = next;
    view.busy = true;
    page_host_redraw();
    return true;
}

bool wifi_setup_scan(void) { return queue(COMMAND_SCAN); }

bool wifi_setup_forget(void) { return view.has_saved && queue(COMMAND_FORGET); }

bool wifi_setup_connect(const struct wifi_network *network, unsigned security,
                        const unsigned char *secret, unsigned n, bool saved) {
    if (!network->ssid_length || network->ssid_length > 32 || security > WIFI_WPA3_SAE ||
        !(network->modes & (1u << security)) || (!view.storage && !view.session))
        return false;
    if (saved) {
        if (n || !view.has_saved || saved_profile.security != security ||
            saved_profile.ssid_length != network->ssid_length ||
            memcmp(saved_profile.ssid, network->ssid, network->ssid_length))
            return false;
    } else if (security == WIFI_OPEN ? n != 0
                                     : n < (security == WIFI_WPA2_PSK ? 8u : 1u) || n > 63 ||
                                           memchr(secret, 0, n))
        return false;
    if (!queue(COMMAND_CONNECT)) return false;
    use_saved = saved;
    candidate = (struct wifi_profile){
        .ssid_length = network->ssid_length, .security = security, .password_length = n};
    memcpy(candidate.ssid, network->ssid, network->ssid_length);
    memcpy(candidate.mac, identity, 6);
    memcpy(candidate.password, secret, n);
    return true;
}

void wifi_setup_standby(bool on) {
    uint64_t now = time_us();
    if (on) {
        if (!standby_since) standby_since = now ? now : 1;
        return;
    }
    if (standby_since && attempting) attempt_deadline += now - standby_since;
    standby_since = 0;
}

bool wifi_setup_pending(void) {
    return initializing || command != COMMAND_NONE || (view.available && backend->pending());
}

bool wifi_setup_startup_pending(void) { return initializing || view.radio.startup_pending; }

static bool attempt(void) {
    candidate_id = backend->connect(&candidate);
    attempting = candidate_id != 0;
    attempt_deadline = time_us() + 60000000;
    return attempting;
}

/* The attempt over, with the saved network or none in its place. */
static void leave(void) {
    attempting = false;
    wipe(&candidate, sizeof(candidate));
    backend->connect(view.has_saved ? &saved_profile : 0);
}

static void load(void) {
    unsigned char data[SETTINGS_SIZE];
    int n = fs_settings_read(FS_SETTING_WIFI, data, sizeof(data));
    bool loaded = n >= 0 && decode(data, (unsigned)n), imported = false;
    wipe(data, sizeof(data));
    view.storage = fs_persistent_ready();
    view.session = fs_session_only();
    view.message = 0;
    if (!loaded) {
        wipe(&saved_profile, sizeof(saved_profile));
        const struct runtime_file *file = runtime_file_find("/system/wifi-profile");
        imported = file && read_profile(&candidate, runtime_file_data(file), file->size);
        if (imported) memcpy(identity, candidate.mac, 6);
        else {
            if (entropy_read(identity, sizeof(identity)) != sizeof(identity)) {
                view.message = "Secure randomness unavailable";
                view.radio.state = WIFI_RADIO_FAILED;
                view.available = false;
                return;
            }
            identity[0] = (identity[0] & 0xfc) | 2;
        }
        /* A new identity is saved at once. An imported profile brings its
         * own, and the record waits until the import connects: one that does
         * not (its network out of range, say) is tried again next boot. */
        if (n != USER_ENOENT) view.message = "Could not read Wi-Fi settings";
        else if (!imported && !store_profile(0)) view.message = "Settings storage unavailable";
    }
    if (!backend->start(identity)) {
        backend->snapshot(&view.radio);
        view.message = view.radio.message;
    } else if (view.has_saved) backend->connect(&saved_profile);
    else if (imported && n == USER_ENOENT) attempt();
    if (!attempting) wipe(&candidate, sizeof(candidate));
}

void wifi_setup_service(void) {
    if (!view.available) return;
    /* The view up to its network list decides the redraw (kernel/wifi/setup.h). */
    struct wifi_setup_view before;
    memcpy(&before, &view, offsetof(struct wifi_setup_view, radio.networks));
    working = true;
    if (initializing) load();
    initializing = false;
    unsigned action = command;
    command = COMMAND_NONE;
    if (action == COMMAND_SCAN) {
        leave();
        backend->scan();
        view.message = 0;
    } else if (action == COMMAND_FORGET) {
        view.saving = true;
        page_host_redraw();
        if (store_profile(0)) {
            view.has_saved = false;
            wipe(&saved_profile, sizeof(saved_profile));
            leave();
            view.message = view.session ? "Session network forgotten" : "Saved network forgotten";
        } else view.message = "Could not forget network";
        view.saving = false;
    } else if (action == COMMAND_CONNECT) {
        attempting = false;
        if (use_saved) candidate = saved_profile;
        if ((use_saved || backend->derive_key(&candidate)) && attempt())
            view.message = "Connecting...";
        else {
            wipe(&candidate, sizeof(candidate));
            view.message = "Could not prepare connection";
        }
    }
    if (view.available) {
        backend->service();
        backend->snapshot(&view.radio);
    }
    if (attempting && view.radio.request_id == candidate_id &&
        view.radio.state == WIFI_RADIO_CONNECTED &&
        view.radio.current.ssid_length == candidate.ssid_length &&
        !memcmp(view.radio.current.ssid, candidate.ssid, candidate.ssid_length) &&
        view.radio.current.modes == (1u << candidate.security)) {
        view.saving = true;
        page_host_redraw();
        if (store_profile(&candidate)) {
            saved_profile = candidate;
            view.has_saved = true;
            view.message = 0;
        } else view.message = "Connected; not saved";
        attempting = false;
        view.saving = false;
        wipe(&candidate, sizeof(candidate));
    } else if (attempting &&
               ((!standby_since && time_us() >= attempt_deadline) ||
                view.radio.state == WIFI_RADIO_FAILED ||
                (view.radio.request_id == candidate_id && view.radio.attempt_failed))) {
        leave();
        view.message = view.has_saved ? "Could not connect" : "Could not connect; check password";
    }
    view.saved = view.has_saved ? profile_name(&saved_profile) : (struct wifi_network){0};
    view.storage = fs_persistent_ready();
    view.busy = false;
    working = false;
    /* Only connection state and visible settings trigger a screen redraw: a
     * stage's message only once it failed. */
    if (view.radio.state != WIFI_RADIO_FAILED) before.radio.message = view.radio.message;
    if (memcmp(&before, &view, offsetof(struct wifi_setup_view, radio.networks)))
        page_host_redraw();
}
