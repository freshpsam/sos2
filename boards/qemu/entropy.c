#include "system/entropy.h"
#include "platform.h"
#include "virtio.h"

/* QEMU's randomness, virtio's. */
static struct virtio_queue queue;
static uint8_t buffer[64] __attribute__((aligned(16)));
static const char unavailable[] = "Random device unavailable";

static const char *start(const struct platform_devices *devices) {
    uintptr_t device = virtio_find(devices, VIRTIO_ENTROPY, 0);
    bool started = device && virtio_start(device, 0, 0) &&
                   virtio_queue_init(&queue, device, 0, 1) && virtio_run(device);
    return started ? 0 : unavailable;
}

/* The device may give fewer bytes than asked for. */
static const char *collect(uint8_t *seed, size_t size) {
    int id;
    for (uint32_t at = 0, written; at < size; at += written) {
        virtio_ask(&queue, &(struct virtio_part){buffer, (uint32_t)size - at, true}, 1);
        while ((id = virtio_take(&queue, &written)) == VIRTIO_NONE)
            if (time_us() - queue.asked_at >= 1000000) return unavailable;
        if (id < 0 || !written || written > size - at) return unavailable;
        memcpy(seed + at, buffer, written);
    }
    wipe(buffer, sizeof(buffer));
    return 0;
}

const struct entropy_source entropy_source = {.start = start, .collect = collect};
