/* The messages of the WCN3620's firmware (its HAL): the calibration and
 * start, then a request and its answer at a time for the station. */
#include "wcn.h"
#include "wlan_wire.h"
#include "platform.h"
#include "wire.h"
#include "../../third_party/wcn36xx/config.h"
_Static_assert(sizeof(struct wcn36xx_hal_msg_header) == 8, "HAL wire header");

static bool fail(struct wcn_hal *h, const char *why) {
    /* A failed key install would otherwise leave its key in tx; nothing reads
     * tx once the HAL has failed. */
    wipe(h->tx, sizeof(h->tx));
    h->failed = true;
    h->ready = false;
    h->error = why;
    return false;
}

static char *labelled(char *p, const char *label, unsigned value, unsigned digits) {
    return hex_digits(stpcpy(p, label), value, digits);
}

static bool unexpected(struct wcn_hal *h, unsigned type, unsigned size) {
    /* Keep enough evidence on the phone to identify a new firmware message.
     * The text survives transport shutdown and later calls on this HAL. */
    char *p = labelled(h->diagnostic, "HAL unexpected: rx=", type, 4);
    p = labelled(p, " want=", h->pending ? h->expected : 0xffff, 4);
    p = labelled(p, " req=", h->pending ? h->request : 0xffff, 4);
    p = labelled(p, " n=", size, 4);
    stpcpy(p, !h->pending ? " idle" : h->sent ? " sent" : " queued");
    return fail(h, h->diagnostic);
}

static bool rejected(struct wcn_hal *h, unsigned status) {
    char *p = stpcpy(stpcpy(h->diagnostic, "HAL rejected: "), h->operation);
    p = labelled(p, " req=", h->request, 4);
    p = labelled(p, " rsp=", h->expected, 4);
    p = labelled(p, " status=", status, 8);
    if (h->request == WCN36XX_HAL_DOWNLOAD_NV_REQ) {
        p = labelled(p, " frag=", h->fragment, 4);
        if (h->nv_restarts) labelled(p, " restart=", h->nv_restarts, 1);
    }
    return fail(h, h->diagnostic);
}

/* Vendor HAL indications are asynchronous, not acknowledgements. These
 * messages need no host action for our non-HT station. Validate their wire
 * bounds without interpreting diagnostic register addresses as MMIO. */
static int informational(struct wcn_hal *h, unsigned type, unsigned size) {
    const char *error = 0;
    switch (type) {
        case WCN36XX_HAL_COEX_IND:
            if (size != sizeof(struct coex_ind_msg)) error = "malformed coexistence indication";
            break;
        case WCN36XX_HAL_OTA_TX_COMPL_IND:
            if (size < 12) error = "short TX indication";
            break;
        case WCN36XX_HAL_PRINT_REG_INFO_IND:
            /* Header, count, scenario, reason, followed by count address/value pairs. */
            if (size < 20 || (size - 20) % 8 || le32(h->rx + 8) > (size - 20) / 8)
                error = "malformed register indication";
            break;
        case WCN36XX_HAL_AVOID_FREQ_RANGE_IND:
            /* Stock carries up to 15 ranges; accept both compact and padded arrays. */
            if (size < 12 || (size - 12) % 8 || le32(h->rx + 8) > 15 ||
                le32(h->rx + 8) > (size - 12) / 8)
                error = "malformed channel-avoidance indication";
            break;
        case WCN36XX_HAL_DEL_BA_IND:
            /* Vendor's packed tHalDelBAIndMsg is 28 bytes. The imported mainline
             * declaration lacks packing and its sizeof includes host padding. */
            if (size < 28) error = "short block-ack indication";
            break;
        case WCN36XX_HAL_RSSI_NOTIFICATION_IND:
            /* The vendor extends the common four-byte RSSI flags with thresholds. */
            if (size < 12) error = "short RSSI indication";
            break;
        case WCN36XX_HAL_TX_PER_HIT_IND:
            if (size != 8) error = "malformed TX-rate indication";
            break;
        default: return 0;
    }
    if (!error) return 1;
    fail(h, error);
    return -1;
}

/* Queues a message, its header filled in, for the next poll to send; minimum
 * is its answer's least size. */
static void request(struct wcn_hal *h, const char *operation, unsigned type, unsigned expected,
                    void *message, unsigned size, unsigned minimum) {
    put16(message, type);
    put16((unsigned char *)message + 2, 0);
    put32((unsigned char *)message + 4, size);
    memcpy(h->tx, message, size);
    h->operation = operation;
    h->tx_size = size;
    h->request = type;
    h->expected = expected;
    h->minimum = minimum;
    h->pending = true;
    h->sent = false;
    h->deadline = 0;
}

/* Power save, from Linux v6.6 drivers/net/wireless/ath/wcn36xx: smd.c's
 * ENTER/EXIT_IMPS (header only) and pmc.c's handling (a refused entry leaves
 * the firmware at full power; an exit always counts as full power). */
enum { POWER_RETRY_US = 10000000, REPLY_US = 3000000 };

static void change_power(struct wcn_hal *h, bool idle) {
    struct wcn36xx_hal_enter_imps_req_msg m = {0};
    _Static_assert(sizeof(m) == sizeof(struct wcn36xx_hal_exit_imps_req_msg), "a header only");
    request(h, idle ? "radio-idle" : "radio-wake",
            idle ? WCN36XX_HAL_ENTER_IMPS_REQ : WCN36XX_HAL_EXIT_IMPS_REQ,
            idle ? WCN36XX_HAL_ENTER_IMPS_RSP : WCN36XX_HAL_EXIT_IMPS_RSP, &m, sizeof(m), 12);
    h->power_request = true;
}

static void power_changed(struct wcn_hal *h, uint64_t now) {
    bool accepted = h->response_size >= 12 && !le32(h->rx + 8);
    h->pending = h->power_request = false;
    if (h->request == WCN36XX_HAL_EXIT_IMPS_REQ) h->power = WCN_POWER_FULL;
    else if (accepted) h->power = WCN_POWER_IDLE;
    else h->power_retry = now + POWER_RETRY_US;
}

void wcn_hal_power(struct wcn_hal *h, enum wcn_power want, uint64_t now) {
    if (!h->ready || h->pending || h->complete || want == h->power) return;
    if (h->power != WCN_POWER_FULL) change_power(h, false);
    else if (now >= h->power_retry) change_power(h, true);
}

void wcn_hal_start(struct wcn_hal *h, struct smd_channel *channel, struct firmware_file nv,
                   const unsigned char mac[6]) {
    *h = (struct wcn_hal){
        .channel = channel, .nv = nv, .bss = 255, .sta = 255, .bss_sta = 255, .self = 255};
    memcpy(h->mac, mac, 6);
}

static bool status(struct wcn_hal *h) {
    /* An error can contain only the status, without the success payload. */
    if (h->response_size < 12) return fail(h, "short HAL response");
    unsigned result = h->expected == WCN36XX_HAL_START_RSP ? le16(h->rx + 8) : le32(h->rx + 8);
    if (result) return rejected(h, result);
    if (h->response_size < h->minimum) return fail(h, "short HAL response");
    return true;
}

static bool restart_nv(struct wcn_hal *h, uint64_t now) {
    /* The supplied Pronto firmware's NV handler returns 5 for a duplicate or
     * out-of-order fragment, clears the partial upload, then sends its reply.
     * A lost sequence after an accepted fragment can therefore be restarted
     * from zero. Do this once, only for a non-final NV fragment: first-fragment,
     * final parsing, other-command, malformed and transport failures stay fatal.
     * Never infer "radio absent" from the legacy host status enum here. */
    if (h->phase || h->request != WCN36XX_HAL_DOWNLOAD_NV_REQ ||
        h->response_size != 12 || le32(h->rx + 8) != 5 || !h->fragment || !h->nv_sent ||
        le16(h->tx + 10) || h->nv_restarts)
        return false;
    ++h->nv_restarts;
    h->nv_sent = h->fragment = 0;
    h->pending = h->sent = h->complete = false;
    h->deadline = 0;
    h->nv_retry_at = now + 100000; /* Bounded backoff; no busy wait in the UI worker. */
    return true;
}

/* The next message of the start: a fragment of the calibration, the
 * configuration, then this station itself. */
static void start_request(struct wcn_hal *h) {
    if (h->phase == 0) {
        unsigned char packet[16 + 3072] = {0};
        unsigned n = h->nv.size - h->nv_sent;
        if (n > 3072) n = 3072;
        put16(packet + 8, h->fragment);
        put16(packet + 10, h->nv_sent + n == h->nv.size);
        put32(packet + 12, n);
        memcpy(packet + 16, h->nv.data + h->nv_sent, n);
        request(h, "nv", WCN36XX_HAL_DOWNLOAD_NV_REQ, WCN36XX_HAL_DOWNLOAD_NV_RSP, packet, n + 16,
                12);
    } else if (h->phase == 1) {
        unsigned char packet[1024] = {0};
        unsigned n = 16;
        for (unsigned i = 0; i < sizeof(wcn36xx_cfg_vals) / sizeof(wcn36xx_cfg_vals[0]); ++i) {
            put16(packet + n, wcn36xx_cfg_vals[i].cfg_id);
            put16(packet + n + 2, 4);
            put32(packet + n + 8, wcn36xx_cfg_vals[i].value);
            n += 12;
        }
        put32(packet + 12, n - 16);
        request(h, "start", WCN36XX_HAL_START_REQ, WCN36XX_HAL_START_RSP, packet, n,
                sizeof(struct wcn36xx_hal_mac_start_rsp_msg));
    } else {
        struct wcn36xx_hal_add_sta_self_req m = {0};
        memcpy(m.self_addr, h->mac, 6);
        request(h, "self", WCN36XX_HAL_ADD_STA_SELF_REQ, WCN36XX_HAL_ADD_STA_SELF_RSP, &m,
                sizeof(m), sizeof(struct wcn36xx_hal_add_sta_self_rsp_msg));
    }
}

/* That message's answer. */
static bool start_answered(struct wcn_hal *h) {
    if (h->phase == 0) {
        h->nv_sent += le32(h->tx + 12);
        ++h->fragment;
        if (h->nv_sent == h->nv.size) ++h->phase;
    } else if (h->phase == 1) {
        struct wcn36xx_hal_mac_start_rsp_msg response;
        memcpy(&response, h->rx, sizeof(response));
        const struct wcnss_wlan_version *v = &response.start_rsp_params.version;
        if (v->major != 1 || v->minor < 3 || v->minor > 5 || !response.start_rsp_params.stations ||
            !response.start_rsp_params.bssids)
            return fail(h, "unsupported WCN3620 HAL firmware version");
        ++h->phase;
    } else {
        const struct wcn36xx_hal_add_sta_self_rsp_msg *r = (const void *)h->rx;
        if (r->self_sta_index == 255 || r->dpu_signature > 7)
            return fail(h, "invalid self station response");
        h->self = r->self_sta_index;
        h->self_dpu = r->dpu_index;
        h->self_signature = r->dpu_signature;
        h->ready = true;
    }
    return true;
}

bool wcn_hal_poll(struct wcn_hal *h, uint64_t now) {
    if (h->failed) return false;
    /* Retain the acknowledged response until its owner consumes it. */
    if (h->ready && h->complete) return true;
    int result = smd_poll(h->channel, now);
    if (result < 0) return fail(h, "wireless HAL transport failed");
    if (!result) return true; /* SMD owns the opening wait; no command is sent yet. */
    /* Queueing, backpressure and the firmware reply have separate budgets.
     * Start the send wait when the worker first services this request. */
    if (h->pending && !h->deadline) h->deadline = now + REPLY_US;
    for (unsigned budget = 0; budget < 8; ++budget) {
        unsigned received;
        result = smd_receive(h->channel, h->rx, sizeof(h->rx), &received, now);
        if (result < 0) return fail(h, "wireless HAL transport failed");
        if (!result) break;
        if (received < 8 || le32(h->rx + 4) != received || le16(h->rx + 2) > 1)
            return fail(h, "malformed HAL response");
        unsigned type = le16(h->rx);
        if (type == WCN36XX_HAL_FATAL_ERROR_IND) return fail(h, "wireless firmware fatal error");
        if (type == WCN36XX_HAL_MISSED_BEACON_IND) {
            if (received != sizeof(struct wcn36xx_hal_missed_beacon_ind_msg))
                return fail(h, "short missed-beacon indication");
            if (h->rx[8] == h->bss && h->bss != 255) h->beacon_missed = true;
        } else if (type == WCN36XX_HAL_DELETE_STA_CONTEXT_IND) {
            if (received != sizeof(struct wcn36xx_hal_delete_sta_context_ind_msg))
                return fail(h, "short station-loss indication");
            const struct wcn36xx_hal_delete_sta_context_ind_msg *r = (const void *)h->rx;
            if (r->sta_id == h->sta && h->sta != 255) {
                h->link_lost = h->sta_lost = true;
                h->sta = 255;
                h->self_dpu = h->self_signature = 0;
            } else if (r->sta_id == h->bss_sta && h->bss != 255) h->link_lost = true;
        } else {
            int indication = informational(h, type, received);
            if (indication < 0) return false;
            if (indication) continue;
            if (!h->pending || !h->sent || type != h->expected)
                return unexpected(h, type, received);
            h->response_size = received;
            if (restart_nv(h, now)) break;
            if (h->power_request) power_changed(h, now);
            else {
                if (!status(h)) return false;
                h->pending = false;
                h->complete = true;
            }
            break;
        }
    }
    /* Indications never renew the deadline, but a queued matching reply wins
     * over timeout even after a delayed worker poll. */
    if (h->pending && now >= h->deadline) return fail(h, "wireless HAL timed out");
    if (h->pending && !h->sent) {
        result = smd_send(h->channel, h->tx, h->tx_size, now);
        if (result < 0) return fail(h, "wireless HAL send failed");
        h->sent = result == 1;
        if (h->sent) h->deadline = now + REPLY_US;
    }
    if (h->ready) return true;
    if (h->complete) {
        h->complete = false;
        if (!start_answered(h)) return false;
    }
    if (!h->ready && !h->pending && now >= h->nv_retry_at) start_request(h);
    return true;
}

static void station_parameters(struct wcn_hal *h, const struct wifi_station *s,
                               struct wcn36xx_hal_config_sta_params_v1 *p) {
    memcpy(p->bssid, s->bssid, 6);
    memcpy(p->mac, s->profile.mac, 6);
    p->aid = s->aid;
    p->listen_interval = 10;
    p->short_preamble_supported = (s->capabilities >> 5) & 1;
    p->sta_index = h->self;
    p->bssid_index = h->bss;
    p->encrypt_type = s->profile.security ? WCN36XX_HAL_ED_CCMP : WCN36XX_HAL_ED_NONE;
    p->rmf = s->rsn.pmf;
    p->supported_rates.op_rate_mode = STA_11bg;
    static const unsigned char dsss[] = {2, 4, 11, 22}, ofdm[] = {12, 18, 24, 36, 48, 72, 96, 108};
    /* limPopulateMatchingRateSet passes sorted, packed IE rates, preserving
     * each basic-rate bit. The HAL uses these bits for its response rates.
     * Array positions are not rate IDs; absent rates must not leave holes. */
    unsigned b = 0, a = 0;
    for (unsigned j = 0; j < sizeof(dsss); ++j)
        for (unsigned i = 0; i < s->rate_count; ++i)
            if ((s->rates[i] & 127) == dsss[j]) {
                p->supported_rates.dsss_rates[b++] = s->rates[i];
                break;
            }
    for (unsigned j = 0; j < sizeof(ofdm); ++j)
        for (unsigned i = 0; i < s->rate_count; ++i)
            if ((s->rates[i] & 127) == ofdm[j]) {
                p->supported_rates.ofdm_rates[a++] = s->rates[i];
                break;
            }
}

/* Each action's message, and its name in a failure's text; then each key's. */
struct action {
    unsigned short request, response;
    const char *name;
};
static const struct action actions[] = {
    [WIFI_SCAN_INIT] = {WCN36XX_HAL_INIT_SCAN_REQ, WCN36XX_HAL_INIT_SCAN_RSP, "scan-init"},
    [WIFI_SCAN_START] = {WCN36XX_HAL_START_SCAN_REQ, WCN36XX_HAL_START_SCAN_RSP, "scan-start"},
    [WIFI_SCAN_END] = {WCN36XX_HAL_END_SCAN_REQ, WCN36XX_HAL_END_SCAN_RSP, "scan-end"},
    [WIFI_SCAN_FINISH] = {WCN36XX_HAL_FINISH_SCAN_REQ, WCN36XX_HAL_FINISH_SCAN_RSP, "scan-finish"},
    [WIFI_JOIN] = {WCN36XX_HAL_JOIN_REQ, WCN36XX_HAL_JOIN_RSP, "join"},
    [WIFI_BSS_ADD] = {WCN36XX_HAL_CONFIG_BSS_REQ, WCN36XX_HAL_CONFIG_BSS_RSP, "bss-add"},
    [WIFI_LINK] = {WCN36XX_HAL_SET_LINK_ST_REQ, WCN36XX_HAL_SET_LINK_ST_RSP, "link-up"},
    [WIFI_BSS_UPDATE] = {WCN36XX_HAL_CONFIG_BSS_REQ, WCN36XX_HAL_CONFIG_BSS_RSP, "bss-update"},
    [WIFI_STA] = {WCN36XX_HAL_CONFIG_STA_REQ, WCN36XX_HAL_CONFIG_STA_RSP, "station"},
    [WIFI_LINK_IDLE] = {WCN36XX_HAL_SET_LINK_ST_REQ, WCN36XX_HAL_SET_LINK_ST_RSP, "link-idle"},
    [WIFI_DELETE_STA] = {WCN36XX_HAL_DELETE_STA_REQ, WCN36XX_HAL_DELETE_STA_RSP, "delete-sta"},
    [WIFI_DELETE_BSS] = {WCN36XX_HAL_DELETE_BSS_REQ, WCN36XX_HAL_DELETE_BSS_RSP, "delete-bss"},
}, keys[] = {
    [WIFI_KEY_PAIRWISE] = {WCN36XX_HAL_SET_STAKEY_REQ, WCN36XX_HAL_SET_STAKEY_RSP, "pairwise-key"},
    [WIFI_KEY_GROUP] = {WCN36XX_HAL_SET_BSSKEY_REQ, WCN36XX_HAL_SET_BSSKEY_RSP, "group-key"},
    [WIFI_KEY_INTEGRITY] = {WCN36XX_HAL_SET_BSSKEY_REQ, WCN36XX_HAL_SET_BSSKEY_RSP,
                            "integrity-key"},
};

/* What the answer to an action tells: false for nonsense. */
static bool action_answered(struct wcn_hal *h, enum wifi_action action) {
    if (action == WIFI_BSS_ADD || action == WIFI_BSS_UPDATE) {
        const struct wcn36xx_hal_config_bss_rsp_msg *r = (const void *)h->rx;
        if (h->response_size < sizeof(*r)) return fail(h, "short BSS response");
        if (r->bss_rsp_params.bss_index == 255 || r->bss_rsp_params.bss_sta_index == 255 ||
            r->bss_rsp_params.ucast_dpu_signature > 7)
            return fail(h, "invalid BSS indexes");
        h->bss = r->bss_rsp_params.bss_index;
        h->bss_sta = r->bss_rsp_params.bss_sta_index;
        h->bss_dpu = r->bss_rsp_params.dpu_desc_index;
        h->bss_signature = r->bss_rsp_params.ucast_dpu_signature;
    } else if (action == WIFI_STA) {
        const struct wcn36xx_hal_config_sta_rsp_msg *r = (const void *)h->rx;
        if (h->response_size < sizeof(*r)) return fail(h, "short station response");
        if (r->params.sta_index == 255 || r->params.bssid_index != h->bss ||
            r->params.uc_ucast_sig > 7)
            return fail(h, "invalid station index or signature");
        h->sta = h->self = r->params.sta_index;
        h->self_dpu = r->params.dpu_index;
        h->self_signature = r->params.uc_ucast_sig;
    } else if (action == WIFI_DELETE_STA) {
        /* WDI_ProcessDelSTARsp keeps the self entry but resets its DPU to
         * the unassociated defaults, rather than retaining the old BSS key. */
        h->sta = 255;
        h->self_dpu = h->self_signature = 0;
    } else if (action == WIFI_DELETE_BSS) h->bss = h->bss_sta = 255;
    else if (action == WIFI_INSTALL_KEY) wipe(h->tx, sizeof(h->tx));
    return true;
}

int wcn_hal_configure(struct wcn_hal *h, enum wifi_action action, const struct wifi_station *s) {
    if (!h->ready) return -1;
    /* Configuration runs at full power: wait out a power change, or leave
     * power save first. */
    if (h->power_request) return 0;
    if (h->power != WCN_POWER_FULL && !h->pending && !h->complete) {
        change_power(h, false);
        return 0;
    }
    const struct wifi_key *key = action == WIFI_INSTALL_KEY ? s->install_key : 0;
    const struct action *a = key ? &keys[key->type] : &actions[action];
    if ((h->pending || h->complete) && h->request != a->request) {
        fail(h, "HAL configuration changed before completion");
        return -1;
    }
    if (h->complete) {
        h->complete = false;
        return action_answered(h, action) ? 1 : -1;
    }
    if (h->pending) return 0;
    union {
        struct wcn36xx_hal_init_scan_req_msg init_scan;
        struct wcn36xx_hal_start_scan_req_msg start_scan;
        struct wcn36xx_hal_end_scan_req_msg end_scan;
        struct wcn36xx_hal_finish_scan_req_msg finish_scan;
        struct wcn36xx_hal_join_req_msg join;
        struct wcn36xx_hal_set_link_state_req_msg link;
        struct wcn36xx_hal_config_bss_req_msg_v1 bss;
        struct wcn36xx_hal_config_sta_req_msg_v1 sta;
        struct wcn36xx_hal_set_sta_key_req_msg sta_key;
        struct wcn36xx_hal_set_bss_key_req_msg bss_key;
        struct wcn36xx_hal_delete_sta_req_msg delete_sta;
        struct wcn36xx_hal_delete_bss_req_msg delete_bss;
    } m;
    memset(&m, 0, sizeof(m));
    unsigned size, minimum = 12;
    switch (action) {
        case WIFI_SCAN_INIT:
            size = sizeof(m.init_scan);
            m.init_scan.mode = HAL_SYS_MODE_SCAN;
            break;
        case WIFI_SCAN_START:
            size = sizeof(m.start_scan);
            m.start_scan.scan_channel = s->channel;
            break;
        case WIFI_SCAN_END:
            size = sizeof(m.end_scan);
            m.end_scan.scan_channel = s->channel;
            break;
        case WIFI_SCAN_FINISH:
            size = sizeof(m.finish_scan);
            m.finish_scan.mode = HAL_SYS_MODE_SCAN;
            m.finish_scan.oper_channel = s->channel;
            break;
        case WIFI_JOIN:
            size = sizeof(m.join);
            memcpy(m.join.bssid, s->bssid, 6);
            memcpy(m.join.self_sta_mac_addr, s->profile.mac, 6);
            m.join.channel = s->channel;
            m.join.link_state = WCN36XX_HAL_LINK_PREASSOC_STATE;
            m.join.max_tx_power = 10;
            break;
        case WIFI_LINK:
        case WIFI_LINK_IDLE:
            size = sizeof(m.link);
            memcpy(m.link.bssid, s->bssid, 6);
            memcpy(m.link.self_mac_addr, s->profile.mac, 6);
            m.link.state = action == WIFI_LINK ? WCN36XX_HAL_LINK_POSTASSOC_STATE
                                               : WCN36XX_HAL_LINK_IDLE_STATE;
            break;
        case WIFI_DELETE_STA:
            if (h->sta == 255) return 1;
            size = sizeof(m.delete_sta);
            m.delete_sta.sta_index = h->sta;
            break;
        case WIFI_DELETE_BSS:
            if (h->bss == 255) return 1;
            size = sizeof(m.delete_bss);
            m.delete_bss.bss_index = h->bss;
            break;
        case WIFI_BSS_ADD:
        case WIFI_BSS_UPDATE: {
            size = sizeof(m.bss) - WCN36XX_DIFF_BSS_PARAMS_V1_NOVHT;
            minimum = sizeof(struct wcn36xx_hal_config_bss_rsp_msg);
            struct wcn36xx_hal_config_bss_params_v1 *b = &m.bss.bss_params;
            memcpy(b->bssid, s->bssid, 6);
            memcpy(b->self_mac_addr, s->profile.mac, 6);
            b->bss_type = WCN36XX_HAL_INFRASTRUCTURE_MODE;
            b->oper_mode = 1;
            b->nw_type = WCN36XX_HAL_11G_NW_TYPE;
            b->short_slot_time_supported = (s->capabilities >> 10) & 1;
            b->beacon_interval = s->beacon_interval;
            b->dtim_period = 1;
            b->oper_channel = s->channel;
            b->rmf = s->rsn.pmf;
            b->ssid.length = s->profile.ssid_length;
            memcpy(b->ssid.ssid, s->profile.ssid, s->profile.ssid_length);
            b->action = action == WIFI_BSS_UPDATE;
            b->rateset.num_rates = s->rate_count;
            memcpy(b->rateset.rate, s->rates, s->rate_count);
            b->max_tx_power = 10;
            station_parameters(h, s, &b->sta);
            /* limAddBss / limStaSendAddBss describe the AP here, not our self
             * station. WDI_ProcessConfigBSSReq always requests a firmware index;
             * only the separate CONFIG_STA request uses ADD_STA_SELF's index. */
            b->sta.type = 1;
            memset(b->sta.mac, 0, sizeof(b->sta.mac));
            b->sta.sta_index = 255;
            b->sta.listen_interval = s->beacon_interval;
            b->sta.action = b->action;
            break;
        }
        case WIFI_STA:
            size = sizeof(m.sta) - WCN36XX_DIFF_STA_PARAMS_V1_NOVHT;
            minimum = sizeof(struct wcn36xx_hal_config_sta_rsp_msg);
            station_parameters(h, s, &m.sta.sta_params);
            break;
        default: { /* WIFI_INSTALL_KEY */
            if (h->bss == 255 || h->sta == 255) return -1;
            struct wcn36xx_hal_keys *k;
            if (key->type == WIFI_KEY_PAIRWISE) {
                size = sizeof(m.sta_key);
                m.sta_key.set_sta_key_params.sta_index = h->bss_sta;
                m.sta_key.set_sta_key_params.enc_type = WCN36XX_HAL_ED_CCMP;
                m.sta_key.set_sta_key_params.single_tid_rc = 1;
                k = &m.sta_key.set_sta_key_params.key[0];
                k->unicast = 1;
                k->direction = WCN36XX_HAL_TX_RX;
            } else {
                size = sizeof(m.bss_key);
                m.bss_key.bss_idx = h->bss;
                m.bss_key.enc_type = key->type == WIFI_KEY_INTEGRITY ? WCN36XX_HAL_ED_AES_128_CMAC
                                                                     : WCN36XX_HAL_ED_CCMP;
                m.bss_key.num_keys = 1;
                m.bss_key.single_tid_rc = 1;
                k = &m.bss_key.keys[0];
                k->direction = WCN36XX_HAL_RX_ONLY;
            }
            k->id = key->index;
            k->length = 16;
            memcpy(k->key, key->key, 16);
            memcpy(k->rsc, key->sequence, sizeof(key->sequence));
        }
    }
    request(h, a->name, a->request, a->response, &m, size, minimum);
    if (key) wipe(&m, sizeof(m));
    return 0;
}

bool wcn_hal_send(struct wcn_hal *h, const void *frame, unsigned size, bool data, uint64_t now) {
    if (!h->ready || h->power != WCN_POWER_FULL || h->power_request) return false; /* Radio off. */
    bool encrypt = ((const unsigned char *)frame)[1] & 0x40, peer = data || encrypt;
    /* WDI_ProcessConfigBSSRsp stores the peer's station, DPU and signature
     * together. WDI_FillTxBd uses that complete tuple for traffic to the AP.
     * CONFIG_STA refreshes our self tuple; its signature cannot be mixed
     * with the peer's DPU, nor can the peer overwrite the self tuple. */
    const struct wcn_tx_info info = {.station = peer ? h->bss_sta : h->self,
                                     .dpu = peer ? h->bss_dpu : h->self_dpu,
                                     .signature = peer ? h->bss_signature : h->self_signature,
                                     .data = data,
                                     .encrypt = encrypt};
    return wcn_dxe_send(frame, size, &info, now);
}
