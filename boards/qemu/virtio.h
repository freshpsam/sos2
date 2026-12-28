#ifndef SOS2_VIRTIO_H
#define SOS2_VIRTIO_H
#include "boot/devices.h"

/* What the drivers of QEMU's devices share (boards/qemu/virtio.c): virtio
 * 1.2's modern MMIO transport and split queues, polled, with neither
 * indirect descriptors, event indexes nor interrupts. The devices reach
 * queues and buffers by their addresses here: all of them are static, so
 * uncached and identity mapped.
 * https://docs.oasis-open.org/virtio/virtio/v1.2/virtio-v1.2.html */
enum { VIRTIO_NET = 1, VIRTIO_BLOCK = 2, VIRTIO_ENTROPY = 4, VIRTIO_GPU = 16, VIRTIO_INPUT = 18,
       VIRTIO_SOUND = 25 };
enum {
    VIRTIO_INTERRUPT = 0x60, /* bit 1: the device's own registers changed */
    VIRTIO_CONFIG = 0x100,   /* where they start */
    VIRTIO_QUEUE_MAX = 64,
    VIRTIO_NONE = -1,
    VIRTIO_BROKEN = -2
};

struct virtio_queue {
    struct {
        uint64_t address;
        uint32_t length;
        uint16_t flags, next;
    } desc[VIRTIO_QUEUE_MAX] __attribute__((aligned(16)));

    volatile struct {
        uint16_t flags, index, ring[VIRTIO_QUEUE_MAX];
    } avail __attribute__((aligned(16)));

    volatile struct {
        uint16_t flags, index;

        struct {
            uint32_t id, length;
        } ring[VIRTIO_QUEUE_MAX];
    } used __attribute__((aligned(16)));

    uintptr_t device;
    unsigned number, size;
    uint16_t seen;                  /* used entries taken back */
    bool offered[VIRTIO_QUEUE_MAX]; /* the device's, by first descriptor */
    uint64_t asked_at;
};

/* A request's buffer: bytes the device reads or, written, writes. */
struct virtio_part {
    const volatile void *data;
    uint32_t bytes;
    bool written;
};

/* The transport of the index-th device of a kind, or 0. */
uintptr_t virtio_find(const struct platform_devices *, unsigned kind, unsigned index);
/* Resets the device and agrees on VIRTIO_F_VERSION_1 and those of the wanted
 * features (the first 32) it offers, which *offered gets. Its queues follow,
 * then virtio_run. */
bool virtio_start(uintptr_t device, uint32_t wanted, uint32_t *offered);
bool virtio_queue_init(struct virtio_queue *, uintptr_t device, unsigned number, unsigned size);
bool virtio_run(uintptr_t device);
/* False once the device failed or wants a reset. */
bool virtio_running(uintptr_t device);
/* Resets the device, which takes back all it was offered, and clears *device. */
void virtio_stop(uintptr_t *device);
/* The device's own registers: size bytes (at most 32) that did not change
 * while they were read, in 32-bit fields, or bytes for a size of no whole
 * words. */
bool virtio_config(uintptr_t device, unsigned at, void *out, unsigned size);

/* Offers a request of count buffers in the descriptors from first on, and
 * tells the device what was offered. */
void virtio_offer(struct virtio_queue *, unsigned first, const struct virtio_part *,
                  unsigned count);
void virtio_kick(struct virtio_queue *);
/* A request the device is done with: its first descriptor and in *written
 * the bytes it wrote. Else VIRTIO_NONE, or VIRTIO_BROKEN for a device that
 * failed or broke the queue's rules. */
int virtio_take(struct virtio_queue *, uint32_t *written);
/* For a queue with one request at a time: offers it; then 1 once the device
 * answered with that many bytes, 0 before, and -1 for any other answer or
 * none in timeout_us. */
void virtio_ask(struct virtio_queue *, const struct virtio_part *, unsigned count);
int virtio_answered(struct virtio_queue *, uint32_t written, uint32_t timeout_us);
#endif
