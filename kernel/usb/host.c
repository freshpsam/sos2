#include "usb_host.h"
#include "platform.h"

/* What the controller drivers share: reading a configuration descriptor's
 * interfaces, and enumerating a device on a controller that leaves
 * addressing to software (EHCI, MUSB), as Linux's hub driver does without
 * its second port reset: endpoint 0's packet size from the first eight bytes
 * of the device descriptor, the address (SET_ADDRESS, then its 2 ms recovery,
 * 10 here as xhci.c gives it), the first configuration read and set, then
 * each HID interface's interrupt IN endpoint opened and the interface
 * attached, or the endpoint closed again for a later interface (a vendor
 * interface, such as a keyboard's configuration channel, attaches as
 * nothing). USB 2.0 9.2.6.3 and 9.4; HID 1.11 7.2. */
enum { REQUEST_US = 500000, ADDRESS_RECOVERY_US = 10000, CONFIGURATION = 512, INTERFACES = 4 };

static uint8_t descriptor[CONFIGURATION];

/* An endpoint's DCI: twice its number, plus one going in. */
static unsigned endpoint_dci(uint8_t address) { return (address & 15) * 2 + (address >> 7); }

unsigned usb_parse_configuration(const uint8_t *c, unsigned size, unsigned slot,
                                 struct usb_interface *out, unsigned limit, bool storage) {
    unsigned count = 0;
    struct usb_interface *current = 0;
    for (unsigned at = 0; at + 2 <= size && c[at] >= 2 && at + c[at] <= size; at += c[at]) {
        const uint8_t *d = c + at;
        if (d[1] == 4 && d[0] >= 9) {
            current = 0;
            /* An Xbox 360 pad's XInput interface reads as a HID boot interface
             * of its own protocol, which kernel/usb/hid.c takes as a gamepad. */
            bool xinput = d[5] == 0xff && d[6] == USB_HID_XINPUT && d[7] == 1,
                 hid = d[5] == USB_CLASS_HID || xinput,
                 stick = storage && d[5] == USB_CLASS_STORAGE && d[6] == 6 && d[7] == 0x50;
            if (!d[3] && (hid || stick) && count < limit) {
                current = &out[count++];
                *current = (struct usb_interface){.number = d[2],
                                                  .class = hid ? USB_CLASS_HID : d[5],
                                                  .subclass = xinput ? 1 : d[6],
                                                  .protocol = xinput ? USB_HID_XINPUT : d[7]};
            }
        } else if (d[1] == 0x21 && d[0] >= 9 && current && current->class == USB_CLASS_HID) {
            if (d[6] == 0x22) current->report_length = (uint16_t)(d[7] | d[8] << 8);
        } else if (d[1] == 5 && d[0] >= 7 && current) {
            unsigned type = d[3] & 3;
            uint16_t packet = (uint16_t)((d[4] | d[5] << 8) & 0x7ff);
            struct usb_endpoint e = {(uint8_t)slot, (uint8_t)endpoint_dci(d[2]), packet};
            if (current->class == USB_CLASS_HID && type == 3 && (d[2] & 0x80) && !current->in.dci) {
                current->in = e;
                current->in_interval = d[6];
            } else if (current->class == USB_CLASS_STORAGE && type == 2) {
                if ((d[2] & 0x80) && !current->in.dci) current->in = e;
                if (!(d[2] & 0x80) && !current->out.dci) current->out = e;
            }
        }
    }
    unsigned kept = 0;
    for (unsigned i = 0; i < count; ++i)
        if (out[i].in.dci && (out[i].class == USB_CLASS_HID || out[i].out.dci))
            out[kept++] = out[i];
    return kept;
}

/* Endpoint 0's packet sizes USB 2.0 allows at each speed (5.5.3). */
static bool packet_valid(enum usb_speed speed, uint8_t packet) {
    if (speed == USB_LOW_SPEED) return packet == 8;
    if (speed == USB_HIGH_SPEED) return packet == 64;
    return packet == 8 || packet == 16 || packet == 32 || packet == 64;
}

const char *usb_enumerate(const struct usb_host *host, unsigned slot, uint8_t address,
                          enum usb_speed speed) {
    if (!address || address > 127) return "no address left";
    host->addressed(slot, 0, speed == USB_LOW_SPEED ? 8 : 64);
    if (!host->control(slot, 0x80, 6, 0x0100, 0, descriptor, 8, REQUEST_US) ||
        descriptor[1] != 1)
        return "its device descriptor did not come";
    uint8_t packet = descriptor[7];
    if (!packet_valid(speed, packet)) return "its device descriptor is not valid";
    host->addressed(slot, 0, packet);
    if (!host->control(slot, 0x00, 5, address, 0, 0, 0, REQUEST_US)) return "it took no address";
    delay_us(ADDRESS_RECOVERY_US);
    host->addressed(slot, address, packet);
    if (!host->control(slot, 0x80, 6, 0x0200, 0, descriptor, 9, REQUEST_US) || descriptor[1] != 2)
        return "its configuration did not come";
    unsigned total = descriptor[2] | descriptor[3] << 8;
    if (total < 9 || total > CONFIGURATION ||
        !host->control(slot, 0x80, 6, 0x0200, 0, descriptor, (uint16_t)total, REQUEST_US))
        return "its configuration did not come";
    struct usb_interface interfaces[INTERFACES];
    unsigned found =
        usb_parse_configuration(descriptor, total, slot, interfaces, INTERFACES, false);
    if (!found) return "it is not a keyboard, mouse or gamepad";
    if (!host->control(slot, 0x00, 9, descriptor[5], 0, 0, 0, REQUEST_US))
        return "it refused its configuration";
    unsigned attached = 0;
    for (unsigned i = 0; i < found; ++i) {
        const struct usb_interface *f = &interfaces[i];
        if (!host->open_in(slot, f->in.dci, f->in.max_packet, f->in_interval)) continue;
        if (usb_hid_attach(host, slot, f->number, f->subclass == 1 ? f->protocol : 0, &f->in,
                           f->report_length))
            ++attached;
        else
            host->close_in(slot, f->in.dci);
    }
    return attached ? 0 : "its keyboard, mouse or gamepad did not start";
}
