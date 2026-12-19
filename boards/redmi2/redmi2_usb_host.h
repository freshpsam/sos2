#ifndef SOS2_REDMI2_USB_HOST_H
#define SOS2_REDMI2_USB_HOST_H
#include <stdbool.h>

/* A keyboard or mouse in an OTG adapter on the USB port (usb_host.c): the
 * adapter seen on the ID pin, VBUS from the charger's boost, the ChipIdea
 * controller run as a host (kernel/usb/ehci.c); unplugged, all of it off
 * again. Why a device does not work shows in the status lines. Polled from
 * CPU 0's loop; standby turns it off until the screen is back. */
void redmi2_usb_host_poll(void);
void redmi2_usb_host_standby(bool on);
#endif
