#ifndef SOS2_QEMU_H
#define SOS2_QEMU_H
#include "boot/devices.h"
#include "desktop/touch.h"
#include "net/net_device.h"

/* QEMU's machines (boards/qemu): their virtio devices, called from CPU 0. */

/* The display as a scanout for what the CPU drew in *out; what was damaged is
 * sent by the polls, or all of it by sync, for a panic's last screen. */
bool qemu_display_init(const struct platform_devices *, struct framebuffer *out);
void qemu_display_damage(unsigned x, unsigned y, unsigned width, unsigned height);
void qemu_display_poll(void);
void qemu_display_sync(void);

void qemu_net_init(const struct platform_devices *, struct net_device *out);

/* The tablet, which must be there, for a screen of that size, and the
 * keyboard, whose keys go to kernel/desktop/keyboard.c by the polls. */
bool qemu_input_init(const struct platform_devices *, uint32_t width, uint32_t height);
/* A failure produces one cancelled event, then no more. */
bool qemu_pointer_poll(struct pointer_event *event, int32_t *wheel_x, int32_t *wheel_y);
void qemu_keyboard_poll(void);
#endif
