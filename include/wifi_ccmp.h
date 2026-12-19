#ifndef SOS2_WIFI_CCMP_H
#define SOS2_WIFI_CCMP_H
#include "wifi_station.h"

/* Software CCMP-128 for radios delivering raw three-address frames.
 * A separate packet number space per key and receive priority. */
struct wifi_ccmp_key {
    uint8_t bytes[16];
    uint64_t rx[9]; /* TID 0-7 (zero also for non-QoS) and management */
    bool valid;
};

struct wifi_ccmp {
    struct wifi_ccmp_key pair, group[4];
    uint64_t tx;
};

bool wifi_ccmp_install(struct wifi_ccmp *, const struct wifi_key *);
/* Input and output must be distinct. Returns the resulting MPDU length,
 * zero on rejection. The Protected bit stays set in both directions. */
unsigned wifi_ccmp_seal(struct wifi_ccmp *, const uint8_t *frame, unsigned size,
                        uint8_t *out, unsigned capacity);
unsigned wifi_ccmp_open(struct wifi_ccmp *, const uint8_t *frame, unsigned size,
                        uint8_t *out, unsigned capacity, struct wifi_rx_status *status);
#endif
