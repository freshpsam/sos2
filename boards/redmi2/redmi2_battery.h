#ifndef SOS2_REDMI2_BATTERY_H
#define SOS2_REDMI2_BATTERY_H
#include "battery.h"
bool redmi2_battery_read(struct battery_view *);
/* The charger woken for its boost, as Linux brings it up (battery.c), and
 * back as it was; false when it cannot be reached or woken. */
bool redmi2_charger_wake(bool wake);
/* The charger's boost onto VBUS for an OTG adapter's device (battery.c):
 * true once it is as asked. */
bool redmi2_otg_vbus(bool on);
/* Whether VBUS comes from outside (a charger, a computer, a powered OTG
 * cable): the SMB1360's USB input; false when it cannot be read. */
bool redmi2_usb_input(bool *present);
/* For the USB host's status line: VBUS as the PM8916's ADC reads USB_IN. */
bool redmi2_vbus_millivolts(unsigned *millivolts);
extern const struct battery_cell redmi2_battery_cell;
#endif
