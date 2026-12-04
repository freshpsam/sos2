#include "redmi2_usb_host.h"
#include "redmi2_battery.h"
#include "redmi2_idle_devices.h"
#include "ehci.h"
#include "page_host.h"
#include "platform.h"

/* The USB port as a host, for an OTG adapter (redmi2_usb_host.h). The
 * adapter grounds the connector's ID pin, which the WT88047 wires to TLMM
 * GPIO 110 (Linux's msm8916-wingtech-wt88047.dts: an extcon-usb-gpio with
 * the pin pulled up, 8 mA), read every 50 ms and taken after two equal
 * reads. Then, as Linux's msm_otg starts a host with the stock DT's
 * vbus_otg-supply: VBUS from the SMB1360's boost (battery.c), the charger
 * woken for it WAKE_US before, unless a powered OTG cable already brings
 * VBUS; the USB block's PHY reset and clocks on (idle_devices.c), and the
 * controller run as an EHCI host with the board's ULPI setup after its
 * reset. A start that fails is not tried again until the adapter comes out
 * and goes back in. While the adapter is in and, a second on, no device
 * works, the status lines say whether the port has power (idle_reason). */
enum {
    TLMM = 0x01000000,
    GPIO_STRIDE = 0x1000,
    ID_GPIO = 110,
    CFG_MASK = 0x3ff,
    ID_CFG = 3u << 6 | 3, /* GPIO function, 8 mA, pull-up, input */
    USB_CAPABILITIES = 0x078d9100,
    POLL_US = 50000,
    SETTLE_US = 100,
    WAKE_US = 100000,
    CHECK_US = 1000000,
    VBUS_MIN_MV = 4000,
};

static enum { IDLE, WAKING, HOSTING, RESTING } state;
static bool pin_set, boosting, cleared;
static unsigned grounded, open;
static uint64_t polled, woke, checked;
static const char *problem, *idle;

static bool id_grounded(void) {
    uintptr_t cfg = TLMM + ID_GPIO * GPIO_STRIDE;
    if (!pin_set) {
        mmio_write32(cfg, (mmio_read32(cfg) & ~(uint32_t)CFG_MASK) | ID_CFG);
        delay_us(SETTLE_US);
        pin_set = true;
    }
    return !(mmio_read32(cfg + 4) & 1);
}

static void stop(void) {
    if (state == HOSTING) {
        ehci_stop();
        redmi2_usb_host_off();
    }
    if (boosting) (void)redmi2_otg_vbus(false);
    (void)redmi2_charger_wake(false);
    boosting = false;
    state = IDLE;
    idle = 0;
}

/* The controller run as a host, with VBUS there. */
static void host(uint64_t now) {
    if (!redmi2_usb_host_power()) {
        stop();
        problem = "the USB controller did not wake";
        return;
    }
    state = HOSTING;
    checked = now;
    const char *failed =
        ehci_start(&(struct ehci_board){USB_CAPABILITIES, redmi2_usb_host_setup});
    if (failed) {
        stop();
        problem = failed;
    }
}

/* VBUS from the boost, unless it comes from outside already (a powered OTG
 * cable): the boost never drives against another supply. */
static void start(uint64_t now) {
    problem = 0;
    bool powered = false;
    if (!redmi2_usb_input(&powered)) {
        problem = "the charger did not answer";
        return;
    }
    if (powered) {
        host(now);
        return;
    }
    state = WAKING;
    woke = now;
    if (!redmi2_charger_wake(true)) {
        stop();
        problem = "the charger did not wake";
    }
}

static void boost(uint64_t now) {
    boosting = true;
    if (!redmi2_otg_vbus(true)) {
        stop();
        problem = "its 5 V supply (the SMB1360's boost) did not start";
        return;
    }
    host(now);
}

/* Why no device works, with the adapter in: no power on the port (VBUS as
 * the PM8916 reads it, taken as there when it cannot be read), or nothing
 * on it that answers. */
static const char *idle_reason(void) {
    unsigned millivolts;
    return redmi2_vbus_millivolts(&millivolts) && millivolts < VBUS_MIN_MV
               ? "the port has no power"
               : "no device found";
}

void redmi2_usb_host_poll(void) {
    if (state == RESTING) return;
    if (state == HOSTING) ehci_poll();
    uint64_t now = time_us();
    if (now - polled < POLL_US) return;
    polled = now;
    /* A boost left on by a restart while it hosted: off before an adapter
     * is looked for. */
    if (!cleared) {
        cleared = true;
        (void)redmi2_otg_vbus(false);
    }
    if (id_grounded()) {
        open = 0;
        if (++grounded == 2 && state == IDLE) start(now);
    } else {
        grounded = 0;
        if (++open == 2) {
            if (state != IDLE) stop();
            problem = 0;
        }
    }
    if (state == WAKING && now - woke >= WAKE_US) boost(now);
    const char *shown = problem ? problem : state == HOSTING ? ehci_problem() : 0;
    if (!shown && state == HOSTING && !ehci_device_working()) {
        if (now - checked >= CHECK_US) {
            checked = now;
            idle = idle_reason();
        }
        shown = idle;
    } else idle = 0;
    page_host_usb_device_status(shown);
}

void redmi2_usb_host_standby(bool on) {
    if (on) {
        if (state != IDLE && state != RESTING) stop();
        state = RESTING;
        problem = 0;
        page_host_usb_device_status(0);
        return;
    }
    if (state == RESTING) state = IDLE;
    grounded = open = 0;
}
