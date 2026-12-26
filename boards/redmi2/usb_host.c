#include "redmi2.h"
#include "soc.h"
#include "qcom/usb.h"
#include "usb/ehci.h"
#include "desktop/page_host.h"

/* The USB port as a host, for an OTG adapter (redmi2.h). The
 * adapter grounds the connector's ID pin, which the WT88047 wires to TLMM
 * GPIO 110 (Linux's msm8916-wingtech-wt88047.dts: an extcon-usb-gpio with
 * the pin pulled up, 8 mA), read every 50 ms and taken after two equal
 * reads. Then, as Linux's msm_otg starts a host with the stock DT's
 * vbus_otg-supply: VBUS from the SMB1360's boost (battery.c), the charger
 * woken for it WAKE_US before, unless a powered OTG cable already brings
 * VBUS; the USB block's PHY reset and clocks on (usb_wake), and the
 * controller run as an EHCI host with the board's ULPI setup after its
 * reset. A start that fails is not tried again until the adapter comes out
 * and goes back in. While the adapter is in and, a second on, no device
 * works, the status lines say whether the port has power (idle_reason). */
enum {
    ID_PIN = 110,
    ID_CONFIG = 3 << 6 | 3, /* GPIO function, 8 mA, pull-up, input */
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

/* The USB block, its PHY's reset and its GCC clocks: the system clock at
 * 80 MHz, GPLL0 / 10, as lk2nd's hsusb_clock_init sets it. */
enum {
    USB = 0x078d9000,
    GENCONFIG_2 = 0x0a0,
    GEN2_SESSION_VALID = 1u << 7,
    CMD_SESSION_VALID = 1u << 25,
    CMD_ASYNC_INTR = 1u << 29,
    CMD_ULPI_STP = 1u << 30,
    ULPI_MISC_A_SET = 0x97,
    ULPI_VBUS_EXTERNAL = 3,
    USB_PHY_BCR = 0x01841028,
    USB_SYSTEM_CBCR = 0x01841004,
    USB_AHB_CBCR = 0x01841008,
    USB_SYSTEM_CMD = 0x01841010,
    USB_SYSTEM_CFG = 0x01841014,
    ROOT_FIELDS = 0x371f, /* divider, source, mode */
    GPLL0_DIV10 = 0x113,
    WAIT_US = 10000,
    USB_US = 100000,
    PHY_RESET_US = 1000,
};

/* The PHY reset through its block reset (GCC_USB2A_PHY_BCR, its "phy" reset
 * in Linux's msm8916.dtsi), the clocks on, and the PHY woken if the
 * controller still holds it suspended (msm_otg_resume): false when the
 * controller cannot be reached (no GPLL0) or the PHY does not wake. */
static bool usb_wake(bool *clocked) {
    *clocked = false;
    if (!(read32(GPLL0_STATUS) & GPLL0_ACTIVE)) return false;
    update32(USB_PHY_BCR, 1, 1);
    delay_us(PHY_RESET_US);
    update32(USB_PHY_BCR, 1, 0);
    delay_us(PHY_RESET_US);
    /* Registers need both clocks, so they run until it is done. */
    bool clocks = true;
    if ((read32(USB_SYSTEM_CFG) & ROOT_FIELDS) != GPLL0_DIV10) {
        update32(USB_SYSTEM_CFG, ROOT_FIELDS, GPLL0_DIV10);
        update32(USB_SYSTEM_CMD, 1, 1);
        clocks = wait_bits(USB_SYSTEM_CMD, 1, 0, WAIT_US);
    }
    if (!clocks || !redmi2_branch(USB_AHB_CBCR, true, WAIT_US) ||
        !redmi2_branch(USB_SYSTEM_CBCR, true, WAIT_US))
        return false;
    *clocked = true;
    update32(USB + USBCMD, CMD_ASYNC_INTR | CMD_ULPI_STP, 0);
    if (read32(USB + PORTSC) & PORTSC_PHCD) {
        update32(USB + PORTSC, PORTSC_PHCD, 0);
        return wait_bits(USB + PORTSC, PORTSC_PHCD, 0, USB_US);
    }
    return true;
}

/* After a controller reset, as lk2nd's udc_init sets it up: the ULPI PHY
 * selected, VBUS taken as valid through the PHY's external input, the
 * session valid, bus access mode. */
static void usb_setup(void) {
    write32(USB + PORTSC, PORTSC_ULPI);
    (void)ulpi_write(USB, ULPI_MISC_A_SET, ULPI_VBUS_EXTERNAL);
    update32(USB + GENCONFIG_2, GEN2_SESSION_VALID, GEN2_SESSION_VALID);
    update32(USB + USBCMD, CMD_SESSION_VALID, CMD_SESSION_VALID);
    write32(USB + SBUSCFG, 0);
    write32(USB + AHB_MODE, AHB_HPROT);
}

/* lk2nd's fastboot ends with udc_stop, which clears the PHY's external VBUS
 * input and resets the controller, with the PHY running. A PHY suspended
 * straight from there is deaf to ULPI and draws about 3 mA in standby; a
 * controller reset does not wake it, a PHY reset does. So the PHY is reset
 * and woken (usb_wake), and the controller reset and set up (usb_setup) in
 * device mode, interrupts off, stopped. Then the suspend, tried whatever
 * failed before it. Without GPLL0 the controller cannot be reached, so the
 * PHY is left alone. */
void redmi2_usb_host_off(void) {
    bool clocked, awake = usb_wake(&clocked);
    if (!clocked) {
        if (read32(GPLL0_STATUS) & GPLL0_ACTIVE) {
            (void)redmi2_branch(USB_SYSTEM_CBCR, false, WAIT_US);
            (void)redmi2_branch(USB_AHB_CBCR, false, WAIT_US);
        }
        return;
    }
    if (awake) {
        write32(USB + USBCMD, CMD_ITC_8 | CMD_RESET);
        awake = wait_bits(USB + USBCMD, CMD_RESET, 0, USB_US);
    }
    if (awake) {
        usb_setup();
        write32(USB + USBMODE, MODE_DEVICE);
        write32(USB + USBINTR, 0);
        write32(USB + DEVICEADDR, 0);
    }
    update32(USB + PORTSC, PORTSC_PHCD, PORTSC_PHCD);
    if (wait_bits(USB + PORTSC, PORTSC_PHCD, PORTSC_PHCD, USB_US))
        update32(USB + USBCMD, CMD_ASYNC_INTR | CMD_ULPI_STP, CMD_ASYNC_INTR | CMD_ULPI_STP);
    (void)redmi2_branch(USB_SYSTEM_CBCR, false, WAIT_US);
    (void)redmi2_branch(USB_AHB_CBCR, false, WAIT_US);
}

/* After the host's reset: also its 15 kohm pull-downs on D+ and D-. */
static void host_setup(void) {
    usb_setup();
    (void)ulpi_write(USB, ULPI_OTG_CONTROL_SET, ULPI_DP_DM_PULLDOWN);
}

static bool id_grounded(void) {
    if (!pin_set) {
        update32(REDMI2_PIN(ID_PIN), PIN_FIELDS, ID_CONFIG);
        delay_us(SETTLE_US);
        pin_set = true;
    }
    return !(read32(REDMI2_PIN(ID_PIN) + PIN_IO) & PIN_IN);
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
    bool clocked;
    if (!usb_wake(&clocked)) {
        if (clocked) redmi2_usb_host_off();
        stop();
        problem = "the USB controller did not wake";
        return;
    }
    state = HOSTING;
    checked = now;
    const char *failed = ehci_start(&(struct ehci_board){USB + USB_CAPABILITIES, host_setup});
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
    desktop_bar_device_error(BAR_DEVICE_USB, shown);
}

void redmi2_usb_host_standby(bool on) {
    if (on) {
        if (state != IDLE && state != RESTING) stop();
        state = RESTING;
        problem = 0;
        desktop_bar_device_error(BAR_DEVICE_USB, 0);
        redmi2_usb_host_off();
        return;
    }
    if (state == RESTING) state = IDLE;
    grounded = open = 0;
}
