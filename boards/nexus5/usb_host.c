#include "nexus5.h"
#include "qcom/usb.h"
#include "usb/ehci.h"
#include "desktop/page_host.h"
#include "platform.h"

/* The USB port as a host, for an OTG adapter (nexus5.h). The adapter
 * grounds the connector's ID pin, which the Nexus 5 gives the PM8941's misc
 * peripheral (Linux's pm8941.dtsi: usb_id, SPMI 0x900, interrupt 0, read by
 * extcon-qcom-spmi-misc.c as a line level, low for a host): its real-time
 * interrupt status, every 50 ms, taken after two equal reads. Then, as
 * Linux's hammerhead device tree has it: the BQ24192's OTG pin high
 * (PM8941 GPIO 35, its "otg-gpio" hog: a constant-high output on S3's
 * 1.8 V), VBUS from its boost (battery.c, the watchdog kicked every 10 s)
 * unless a powered OTG cable already brings it, and the ChipIdea
 * controller, lent by the fastboot link (usb.c) when no computer is using
 * it, run as an EHCI host with LK's ULPI and bus settings after its reset
 * (usb.c's nexus5_usb_init) and host mode's pull-downs. Unplugged, the boost
 * is off and the link is back. A start that fails is not tried again until
 * the adapter comes out and goes back in. */
enum {
    MISC_INT_RT_STS = 0x0910,
    USB_ID_HIGH = 1u << 0,
    OTG_GPIO = 35, /* the PM8941's */
    OUTPUT_HIGH = 1u << 4 | 1, /* a digital output, its constant source inverted */
    CMOS_HIGH = 3,
    USB = 0xf9a55000,
    POLL_US = 50000,
    POWERED_POLLS = 60, /* 3 s */
    KICK_US = 10000000,
};

static enum { IDLE, HOSTING, RESTING } state;

static bool boosting, tried, cleared;
static unsigned grounded, open;
static uint64_t polled, kicked;
static const char *problem;

/* After the controller's reset: the ULPI PHY, LK's bus settings
 * (nexus5_usb_init's), and the pull-downs. */
static void after_reset(void) {
    write32(USB + PORTSC, PORTSC_ULPI);
    write32(USB + SBUSCFG, 0);
    write32(USB + AHB_MODE, AHB_HPROT);
    (void)ulpi_write(USB, ULPI_OTG_CONTROL_SET, ULPI_DP_DM_PULLDOWN);
}

static void stop(void) {
    ehci_stop();
    if (boosting) (void)nexus5_otg_vbus(false);
    boosting = false;
    nexus5_usb_reclaim();
    state = IDLE;
}

/* VBUS from the boost, unless it comes from outside already (a powered OTG
 * cable): the boost never drives against another supply. */
static void start(void) {
    problem = 0;
    bool powered = false;
    if (!nexus5_usb_input(&powered)) {
        problem = "the charger did not answer";
        return;
    }
    boosting = !powered;
    if (boosting && !nexus5_pmic_gpio(OTG_GPIO, OUTPUT_HIGH, -1, CMOS_HIGH)) {
        boosting = false;
        problem = "the charger's OTG pin (PM8941 GPIO 35) did not take";
        return;
    }
    nexus5_usb_release();
    if (boosting && !nexus5_otg_vbus(true)) {
        (void)nexus5_otg_vbus(false);
        boosting = false;
        nexus5_usb_reclaim();
        problem = "its 5 V supply (the BQ24192's boost) did not start";
        return;
    }
    kicked = time_us();
    state = HOSTING;
    const char *failed = ehci_start(&(struct ehci_board){USB + USB_CAPABILITIES, after_reset});
    if (failed) {
        stop();
        problem = failed;
    }
}

void nexus5_usb_host_poll(void) {
    if (state != HOSTING && !nexus5_usb_power_poll(state == RESTING)) return;
    if (state == RESTING) return;
    if (state == HOSTING) ehci_poll();
    uint64_t now = time_us();
    if (state == HOSTING && boosting && now - kicked >= KICK_US) {
        kicked = now;
        nexus5_otg_kick();
    }
    if (now - polled < POLL_US) return;
    polled = now;
    /* A boost left on by a restart while it hosted: charging again before
     * an adapter is looked for, as on the Redmi 2. */
    if (!cleared) {
        cleared = true;
        nexus5_otg_clear();
    }
    uint8_t line;
    if (!nexus5_pmic_read(MISC_INT_RT_STS, &line)) {
        problem = "its ID line (the PM8941's) could not be read";
        desktop_bar_device_error(BAR_DEVICE_USB, problem);
        return;
    }
    if (!(line & USB_ID_HIGH)) {
        open = 0;
        ++grounded;
        /* Never while a computer uses the fastboot link: an adapter and a
         * computer cannot share the port, so the ID line would be misread.
         * With VBUS from outside, which a computer brings too, the link gets
         * POWERED_POLLS to be configured first; a powered OTG cable's never
         * is. */
        bool powered = false;
        /* A computer that configured the link powers VBUS: without that,
         * the link is one a computer left, whose unplugging reset nothing. */
        if (nexus5_usb_configured() && (!nexus5_usb_input(&powered) || powered)) grounded = 0;
        else if (grounded >= 2 && state == IDLE && !tried &&
                 (!nexus5_usb_input(&powered) || !powered || grounded >= POWERED_POLLS)) {
            tried = true;
            start();
        }
    } else {
        grounded = 0;
        if (++open == 2) {
            if (state == HOSTING) stop();
            problem = 0;
            tried = false;
        }
    }
    desktop_bar_device_error(BAR_DEVICE_USB,
                             problem ? problem : state == HOSTING ? ehci_problem() : 0);
}

void nexus5_usb_host_standby(bool on) {
    if (on) {
        if (state == HOSTING) stop();
        state = RESTING;
        problem = 0;
        desktop_bar_device_error(BAR_DEVICE_USB, 0);
        return;
    }
    if (state == RESTING) state = IDLE;
    grounded = open = 0;
    tried = false;
}
