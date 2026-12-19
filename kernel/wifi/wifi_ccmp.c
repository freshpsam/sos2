/* IEEE 802.11 CCMP-128, over hostap's AES-CCM. The station handles BIP
 * itself. Keep all crypto on the radio worker, including queued transmits. */
#include "utils/includes.h"
#include "utils/common.h"
#include "crypto/aes_wrap.h"
#include "wifi_ccmp.h"

#define PN_MAX 0xffffffffffffull

bool wifi_ccmp_install(struct wifi_ccmp *c, const struct wifi_key *key) {
    struct wifi_ccmp_key *k;
    if (key->type == WIFI_KEY_PAIRWISE && !key->index) k = &c->pair;
    else if (key->type == WIFI_KEY_GROUP && key->index < 4) k = &c->group[key->index];
    else return key->type == WIFI_KEY_INTEGRITY; /* held by wifi_auth */
    if (k->valid && !os_memcmp_const(k->bytes, key->key, 16)) return true;
    memcpy(k->bytes, key->key, 16);
    for (unsigned i = 0; i < 9; ++i) k->rx[i] = WPA_GET_LE64(key->sequence) & PN_MAX;
    if (k == &c->pair) c->tx = 0;
    k->valid = true;
    return true;
}

/* Mask mutable header fields. The nonce is priority (bit 4 for management),
 * transmitter address and the six-byte packet number, most significant first. */
static unsigned parameters(const uint8_t *f, uint64_t pn, uint8_t nonce[13], uint8_t aad[24]) {
    bool management = !(f[0] & 0x0c), qos = f[0] == 0x88;
    nonce[0] = management ? 0x10 : qos ? f[24] & 15 : 0;
    memcpy(nonce + 1, f + 10, 6);
    for (unsigned i = 0; i < 6; ++i) nonce[12 - i] = pn >> (8 * i);
    aad[0] = management ? f[0] : f[0] & 0x8f;
    aad[1] = f[1] & 0xc7;
    memcpy(aad + 2, f + 4, 18);
    aad[20] = f[22] & 15;
    aad[21] = 0;
    aad[22] = nonce[0];
    aad[23] = 0;
    return qos ? 24 : 22;
}

unsigned wifi_ccmp_seal(struct wifi_ccmp *c, const uint8_t *f, unsigned n,
                        uint8_t *out, unsigned capacity) {
    /* The station transmits non-QoS data and individual SA Query actions. */
    if (!c->pair.valid || c->tx == PN_MAX || n < 24 || n > 2304 || capacity < n + 32 ||
        (f[0] != 0x08 && f[0] != 0xd0) || !(f[1] & 0x40) || (f[4] & 1))
        return 0;
    uint64_t pn = ++c->tx;
    uint8_t nonce[13], aad[24];
    unsigned length = parameters(f, pn, nonce, aad);
    memcpy(out, f, 24);
    WPA_PUT_LE16(out + 24, pn);
    out[26] = 0;
    out[27] = 0x20; /* ExtIV, pairwise key 0 */
    WPA_PUT_LE32(out + 28, pn >> 16);
    /* hostap emits a whole last counter block even for a short tail; wipe
     * any trailing keystream bytes left beyond the 8-byte MIC. */
    if (aes_ccm_ae(c->pair.bytes, 16, nonce, 8, f + 24, n - 24, aad, length,
                   out + 32, out + n + 8)) {
        wifi_crypto_wipe(out + 32, n - 8);
        return 0;
    }
    wifi_crypto_wipe(out + n + 16, 16);
    return n + 16;
}

unsigned wifi_ccmp_open(struct wifi_ccmp *c, const uint8_t *f, unsigned n,
                        uint8_t *out, unsigned capacity, struct wifi_rx_status *status) {
    if (n < 40 || n > 2320 || capacity < n || !(f[1] & 0x40) || (f[1] & 0x84) || (f[22] & 15))
        return 0;
    bool management = f[0] == 0xd0 || f[0] == 0xc0 || f[0] == 0xa0;
    bool qos = f[0] == 0x88, group = f[4] & 1;
    if (management ? (group || (f[1] & 3)) : ((f[0] != 8 && !qos) || (f[1] & 3) != 2))
        return 0;
    unsigned header = qos ? 26 : 24;
    if (n < header + 16 || (qos && (f[24] & 0x88))) return 0;
    const uint8_t *iv = f + header;
    unsigned index = iv[3] >> 6;
    if (iv[2] || (iv[3] & 63) != 0x20 || (!group && index)) return 0;
    struct wifi_ccmp_key *k = group ? &c->group[index] : &c->pair;
    unsigned priority = management ? 8 : qos ? f[24] & 7 : 0;
    uint64_t pn = WPA_GET_LE16(iv) | (uint64_t)WPA_GET_LE32(iv + 4) << 16;
    if (!k->valid || pn <= k->rx[priority]) return 0;
    uint8_t nonce[13], aad[24];
    unsigned length = parameters(f, pn, nonce, aad);
    if (aes_ccm_ad(k->bytes, 16, nonce, 8, iv + 8, n - header - 16, aad, length,
                   f + n - 8, out + header)) {
        wifi_crypto_wipe(out, n);
        return 0;
    }
    memcpy(out, f, header);
    wifi_crypto_wipe(out + n - 16, 16);
    k->rx[priority] = pn;
    *status = (struct wifi_rx_status){.decrypted = true, .management = management, .key_index = index};
    return n - 16;
}
