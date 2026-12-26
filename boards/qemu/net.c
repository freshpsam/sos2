#include "qemu.h"
#include "platform.h"
#include "virtio.h"

/* QEMU's Ethernet, virtio's: the header is 12 bytes even without merged
 * receive buffers. Neither offload nor multiqueue is negotiated. */
enum {
    RECEIVE = 0, /* queues */
    TRANSMIT = 1,
    BUFFERS = VIRTIO_QUEUE_MAX,
    HEADER_SIZE = 12,
    BUFFER_SIZE = HEADER_SIZE + NET_FRAME_MAX,
    HAS_MAC = 1 << 5,
    HAS_STATUS = 1 << 16
};
static struct virtio_queue queues[2];
static uint8_t buffers[2][BUFFERS][BUFFER_SIZE] __attribute__((aligned(16)));
static uintptr_t device;
static bool has_status;

static void stop(void) { virtio_stop(&device); }

static bool online(void) { return device != 0; }

static bool link(void) {
    return device && (!has_status || (mmio_read8(device + VIRTIO_CONFIG + 6) & 1));
}

static void post(unsigned id) {
    virtio_offer(&queues[RECEIVE], id,
                 &(struct virtio_part){buffers[RECEIVE][id], BUFFER_SIZE, true}, 1);
}

/* Takes back what was sent; false for a device that broke the rules. */
static bool reclaim(void) {
    uint32_t bytes;
    int id;
    while ((id = virtio_take(&queues[TRANSMIT], &bytes)) >= 0)
        if (bytes) return false;
    return id == VIRTIO_NONE;
}

/* Hands over the frames received, of half the buffers at most, and offers
 * the buffers again. */
static bool deliver(void (*receive)(const void *, unsigned)) {
    uint32_t bytes;
    int id = VIRTIO_NONE;
    unsigned taken = 0;
    for (; taken < BUFFERS / 2 && (id = virtio_take(&queues[RECEIVE], &bytes)) >= 0; ++taken) {
        const uint8_t *data = buffers[RECEIVE][id];
        if (bytes < HEADER_SIZE || bytes > BUFFER_SIZE) return false;
        /* A short frame or unnegotiated checksum/GSO request is dropped.
         * num_buffers has no meaning without VIRTIO_NET_F_MRG_RXBUF. */
        if (bytes >= HEADER_SIZE + 14 && !data[0] && !data[1])
            receive(data + HEADER_SIZE, bytes - HEADER_SIZE);
        post((unsigned)id);
    }
    if (taken) virtio_kick(&queues[RECEIVE]);
    return id != VIRTIO_BROKEN;
}

static void poll(void (*receive)(const void *, unsigned)) {
    if (device && (!reclaim() || !deliver(receive))) stop();
}

static bool send(const void *data, unsigned length) {
    if (!link() || length < 14 || length > NET_FRAME_MAX) return false;
    struct virtio_queue *q = &queues[TRANSMIT];
    for (unsigned id = 0; id < BUFFERS; ++id)
        if (!q->offered[id]) {
            uint8_t *out = buffers[TRANSMIT][id];
            memset(out, 0, HEADER_SIZE);
            memcpy(out + HEADER_SIZE, data, length);
            virtio_offer(q, id, &(struct virtio_part){out, HEADER_SIZE + length, false}, 1);
            virtio_kick(q);
            return true;
        }
    return false;
}

void qemu_net_init(const struct platform_devices *devices, struct net_device *out) {
    *out = (struct net_device){
        .online = online, .link = link, .poll = poll, .send = send, .stop = stop};
    uint32_t offered;
    if (virtio_find(devices, VIRTIO_NET, 1) || !(device = virtio_find(devices, VIRTIO_NET, 0)))
        return;
    if (!virtio_start(device, HAS_MAC | HAS_STATUS, &offered) || !(offered & HAS_MAC) ||
        !virtio_config(device, 0, out->mac, sizeof(out->mac)) || !mac_valid(out->mac) ||
        !virtio_queue_init(&queues[RECEIVE], device, RECEIVE, BUFFERS) ||
        !virtio_queue_init(&queues[TRANSMIT], device, TRANSMIT, BUFFERS) || !virtio_run(device)) {
        stop();
        return;
    }
    has_status = offered & HAS_STATUS;
    for (unsigned id = 0; id < BUFFERS; ++id) post(id);
    virtio_kick(&queues[RECEIVE]);
}
