#ifndef SOS2_EHCI_H
#define SOS2_EHCI_H
#include <stdbool.h>
#include <stdint.h>

/* USB host on the phones' ChipIdea (TDI) EHCI cores (kernel/usb/ehci.c):
 * host mode through USBMODE, a port's speed in PORTSC, and the root port's
 * own transaction translator for low- and full-speed devices. One controller
 * at a time, a device on each root port (no hubs), polled on CPU 0; the
 * devices' HID interfaces go to kernel/usb/hid.c. */
struct ehci_board {
    uintptr_t capabilities; /* the capability registers */
    /* After the controller's reset, before it runs: the board's settings
     * (the ULPI PHY selected, its bus settings, the PHY's pull-downs). */
    void (*after_reset)(void);
};

/* The controller reset into host mode and run; NULL, or why not. */
const char *ehci_start(const struct ehci_board *board);
/* Its devices let go and the controller halted. */
void ehci_stop(void);
/* Ports watched (a device attached once settled for 100 ms, released when
 * it goes), and completed reports delivered: on CPU 0's loop. */
void ehci_poll(void);
/* Why the device last attached does not work, or NULL. */
const char *ehci_problem(void);
/* A device attached and working. */
bool ehci_device_working(void);
#endif
