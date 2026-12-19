#ifndef SOS2_REDMI2_IDLE_DEVICES_H
#define SOS2_REDMI2_IDLE_DEVICES_H
#include <stdbool.h>

/* Once at boot: devices SOS2 does not use, the motion sensor and USB among
 * them, put into their lowest-power state. */
void redmi2_idle_devices_init(void);
/* As each standby begins: the USB PHY reset and suspended again (with the
 * cable out). */
void redmi2_idle_devices_standby(void);
/* At each wake from standby, whose whole-chip sleeps may have cut the motion
 * sensor's supply (L17, rails.c): the poll, from the awake loop, puts it
 * back to sleep once it can answer, retrying a few times. */
void redmi2_idle_devices_wake(void);
void redmi2_idle_devices_poll(void);

/* The USB block for host mode (usb_host.c): the PHY reset and woken with
 * the controller's clocks on (false when it cannot be), the board's setup
 * after the controller's reset (the ULPI PHY, bus settings and host mode's
 * pull-downs), and the block back off as boot leaves it. */
bool redmi2_usb_host_power(void);
void redmi2_usb_host_setup(void);
void redmi2_usb_host_off(void);

#endif
