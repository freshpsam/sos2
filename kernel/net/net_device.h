#ifndef SOS2_NET_DEVICE_H
#define SOS2_NET_DEVICE_H
#include "boot/devices.h"
#define NET_FRAME_MAX 1514u

/* Bounded Ethernet interface. A Wi-Fi backend can present associated Ethernet
 * frames here without changing TCP, DNS or the native process API. */
struct net_device {
    bool (*online)(void);
    bool (*link)(void);
    void (*poll)(void (*receive)(const void *, unsigned));
    bool (*send)(const void *, unsigned);
    void (*stop)(void);
    /* Absolute time of a timed receiver's next service, or NULL for a NIC
     * whose hardware RX ring needs regular main-loop polls. */
    uint64_t (*next_poll)(void);
    uint8_t mac[6];
};

void board_network_init(const struct platform_devices *, struct net_device *);

static inline bool mac_valid(const uint8_t *mac) {
    return !(mac[0] & 1) && (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]);
}
#endif
