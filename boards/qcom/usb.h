#ifndef SOS2_QCOM_USB_H
#define SOS2_QCOM_USB_H
#include "io.h"

/* The phones' USB controller, ChipIdea's (LK's hsusb.h), as what sets it up
 * for a device or a host (kernel/usb/ehci.c) needs it: registers from the
 * block's base, and those of the ULPI PHY behind it. */
enum {
    SBUSCFG = 0x090,
    AHB_MODE = 0x098,
    AHB_HPROT = 8,
    USB_CAPABILITIES = 0x100, /* the host's registers */
    USBCMD = 0x140,
    CMD_RESET = 1u << 1,
    CMD_ITC_8 = 8u << 16, /* interrupt threshold, as LK sets it */
    USBINTR = 0x148,
    DEVICEADDR = 0x154,
    ULPI_VIEWPORT = 0x170,
    ULPI_WAKEUP = 1u << 31,
    ULPI_RUN = 1u << 30,
    ULPI_WRITE = 1u << 29,
    PORTSC = 0x184,
    PORTSC_ULPI = 2u << 30,
    PORTSC_PHCD = 1u << 23, /* PHY suspend, acknowledged when its clock stops */
    USBMODE = 0x1a8,
    MODE_DEVICE = 2,
    /* The PHY's: the pull-downs on D+ and D- that make it a host's, which a
     * device's pull-up overcomes (ULPI 1.1: OTG Control's set address). */
    ULPI_OTG_CONTROL_SET = 0x0b,
    ULPI_DP_DM_PULLDOWN = 3u << 1,
    ULPI_US = 10000
};

/* A PHY register written through the viewport of the block at usb, its
 * wake-up first as Linux's ci_ulpi_write sends it; only the write itself must
 * finish. */
static inline bool ulpi_write(uintptr_t usb, uint8_t reg, uint8_t value) {
    write32(usb + ULPI_VIEWPORT, ULPI_WAKEUP | ULPI_WRITE);
    (void)wait_bits(usb + ULPI_VIEWPORT, ULPI_WAKEUP, 0, ULPI_US);
    write32(usb + ULPI_VIEWPORT, ULPI_RUN | ULPI_WRITE | (uint32_t)reg << 16 | value);
    return wait_bits(usb + ULPI_VIEWPORT, ULPI_RUN, 0, ULPI_US);
}
#endif
