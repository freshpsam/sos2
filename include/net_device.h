#ifndef SOS2_NET_DEVICE_H
#define SOS2_NET_DEVICE_H
#include "fdt.h"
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
    /* Wi-Fi shares its buffered randomness with the station. A wired NIC uses kernel entropy. */
    size_t (*random)(void *out, size_t size);
    uint8_t mac[6];
    uint32_t rx_packets, tx_packets;
};

void board_network_init(const struct platform_devices *, struct net_device *);
bool virtio_net_init(const struct platform_devices *, struct net_device *);
#endif
