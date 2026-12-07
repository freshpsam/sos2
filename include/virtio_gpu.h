#ifndef SOS2_VIRTIO_GPU_H
#define SOS2_VIRTIO_GPU_H
#include "fdt.h"

/* QEMU's virtio-gpu as a scanout for what the CPU drew. Call only from the
 * boot CPU. Rendering writes the returned shadow surface; the device reads a
 * separate snapshot, refreshed only once the previous frame's flush completed. */
bool virtio_gpu_init(const struct platform_devices *, struct framebuffer *);
void virtio_gpu_damage(unsigned x, unsigned y, unsigned width, unsigned height);
void virtio_gpu_poll(void);
/* Bounded drain for a terminal error screen; ordinary frames stay asynchronous. */
bool virtio_gpu_sync(void);
#endif
