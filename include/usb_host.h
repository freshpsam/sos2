#ifndef SOS2_USB_HOST_H
#define SOS2_USB_HOST_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "user_abi.h"

/* USB as a host, shared by the controller drivers (a PC's xHCI, the phones'
 * ChipIdea EHCI, the tablet's MUSB) and the class drivers above them: the
 * keyboards, pointers and gamepads of kernel/usb/hid.c, and PC Wi-Fi.
 * Everything is polled on CPU 0. */

/* A configured endpoint: a device ("slot", numbered by its controller's
 * driver) and its endpoint (DCI: twice its number, plus one going in). */
struct usb_endpoint {
    uint8_t slot, dci;
    uint16_t max_packet;
};

/* A controller driver, as its class drivers reach it. */
struct usb_host {
    /* A control transfer on endpoint 0, waited for (up to timeout_us). */
    bool (*control)(unsigned slot, uint8_t type, uint8_t request, uint16_t value, uint16_t index,
                    void *data, uint16_t length, uint32_t timeout_us);
    /* An interrupt IN transfer started, repeated after each completion,
     * which reaches the class driver's report hook. */
    bool (*interrupt_in)(const struct usb_endpoint *e, void *data, uint32_t length);
    /* For usb_enumerate: the address and endpoint 0's packet size the
     * device now answers with, an interface's interrupt IN endpoint readied
     * for interrupt_in, and that endpoint let go again when its interface
     * does not attach. */
    void (*addressed)(unsigned slot, uint8_t address, uint16_t packet);
    bool (*open_in)(unsigned slot, uint8_t dci, uint16_t max_packet, uint8_t interval);
    void (*close_in)(unsigned slot, uint8_t dci);
};

enum { USB_CLASS_HID = 3 };
enum usb_speed { USB_FULL_SPEED, USB_LOW_SPEED, USB_HIGH_SPEED };

/* A HID interrupt IN endpoint, or the PC radio's bulk IN and OUT pair. */
struct usb_interface {
    uint8_t number, class, subclass, protocol;
    uint16_t report_length;
    struct usb_endpoint in, out;
    uint8_t in_interval;
};

/* List up to limit HID interfaces from a configuration descriptor. */
unsigned usb_parse_configuration(const uint8_t *c, unsigned size, unsigned slot,
                                 struct usb_interface *out, unsigned limit);

/* A device just reset on a root port of a controller without its own
 * addressing (EHCI, MUSB), answering at address 0: its descriptors read, the
 * address given, its first configuration set and its HID interfaces
 * attached (kernel/usb/host.c). NULL, or the step that failed. */
const char *usb_enumerate(const struct usb_host *host, unsigned slot, uint8_t address,
                          enum usb_speed speed);

/* Keyboards, pointers and gamepads (kernel/usb/hid.c). usb_parse_configuration
 * lists an Xbox 360 pad's XInput interface (vendor class, subclass 0x5d,
 * protocol 1), which has no report descriptor, as a HID boot interface of
 * protocol USB_HID_XINPUT. */
enum { USB_HID_XINPUT = 0x5d };
bool usb_hid_attach(const struct usb_host *host, unsigned slot, unsigned interface,
                    uint8_t protocol, const struct usb_endpoint *in, uint16_t report_length);
void usb_hid_report(const struct usb_host *host, unsigned slot, uint8_t dci, const uint8_t *data,
                    uint32_t length);
/* A device gone: its keyboards, pointers and gamepads let go. */
void usb_hid_detach(const struct usb_host *host, unsigned slot);
/* A permanently stopped interrupt endpoint on a device still connected. */
void usb_hid_detach_endpoint(const struct usb_host *host, unsigned slot, uint8_t dci);
/* What an attached interface is, as these bits. */
enum { USB_HID_KEYBOARD = 1, USB_HID_POINTER = 2, USB_HID_VOLUME = 4, USB_HID_GAMEPAD = 8 };
unsigned usb_hid_kinds(const struct usb_host *host, unsigned slot, uint8_t dci);
/* Every attached device's kinds together. */
unsigned usb_hid_attached(void);
/* SYS_GAMEPAD_READ: the first count gamepad slots (USER_GAMEPAD_MAX at most). */
void usb_gamepad_read(struct user_gamepad *pads, unsigned count);

/* A keyboard and mouse that are not USB (a PC's PS/2 ones, boards/pc/ps2.c),
 * through the same queues: a Linux key code pressed or released, and a
 * relative pointer's motion (in the screen's pixels, y down), wheel (up
 * positive) and first button. */
void usb_hid_key(uint8_t code, bool down);
void usb_hid_motion(int32_t dx, int32_t dy, int32_t wheel, bool down);
/* Key events with repeat, as kernel/input.c's. */
bool usb_keyboard_poll(struct user_event *event);

/* The pointer, in the screen's pixels (usb_input_screen's). */
struct usb_pointer {
    int32_t x, y, wheel;
    bool down, moved;
};

bool usb_pointer_poll(struct usb_pointer *pointer);
/* The screen, and the desktop's part of it, which holds the pointer:
 * absolute pointers span the screen, relative ones move inside the area. */
void usb_input_screen(uint32_t screen_width, uint32_t screen_height, uint32_t left, uint32_t top,
                      uint32_t width, uint32_t height);

/* A phone's or the tablet's keyboard and mouse (kernel/usb/desktop.c): the
 * pointer moved over the screen's drawing coordinates, shown by the cursor
 * as large as the desktop is shown, and given to the desktop as a touch at
 * the panel's pixel; keys to the desktop. Polled from board_input; in
 * standby the cursor hides and input is dropped. */
struct framebuffer;
void usb_desktop_init(struct framebuffer *screen);
void usb_desktop_poll(void);
void usb_desktop_standby(bool on);
#endif
