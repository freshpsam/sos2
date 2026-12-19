#include "gta7lite.h"
#include "platform.h"

/* The USB-C port's roles, for a keyboard or mouse plugged into the tablet:
 * the MT6370's Type-C port controller, TCPCI's registers at 0x4E on I2C5
 * beside its PMU (Linux's mfd/mt6370.c: MT6370_USBC_I2CADDR), and its
 * charger's boost for VBUS. As LK leaves it the port is a sink, which a
 * charger or computer powers. With nothing powering it, the controller
 * toggles between presenting Rp and Rd (dual-role, as Linux's
 * tcpci_start_toggling starts it, Rd first as the stock DT's try-sink role
 * does) until something answers: Rd on CC1 or CC2 while it presents Rp is a
 * sink (a keyboard, a mouse's receiver, an OTG adapter), which, if it stays
 * one while the tablet tries to be the sink for 150 ms (Try.SNK, so that a
 * computer or phone that can be either powers the tablet), gets Rp held,
 * the charger's boost (CHG_CTRL1's OPA_MODE, as Linux's mt6370-charger.c
 * enables its usb-otg-vbus regulator) and the USB controller as a host
 * (usb_host.c); Rp while it presents Rd is a charger or computer, which
 * gets Rd held, and the port is left alone again until its VBUS goes. The
 * controller is set up as Linux's tcpci_init and tcpci_mt6370.c's vendor
 * sequence set it up, and only while nothing powers the port. Polled every
 * 50 ms; a sink must read gone twice in a row to count as gone.
 * TCPCI 2.0: 4.4 (registers), 4.4.5.2 (ROLE_CONTROL), 4.4.5.4 (CC_STATUS),
 * 4.4.6 (COMMAND). */
enum {
    TCPC = 0x4e,
    PMU = 0x34,
    VENDOR_ID = 0x00, /* 16 bits: 0x29cf */
    ALERT = 0x10,     /* 16 bits, write-one-to-clear */
    POWER_STATUS_MASK = 0x14,
    ROLE_CONTROL = 0x1a,
    FAULT_CONTROL = 0x1b,
    CC_STATUS = 0x1d,
    POWER_STATUS = 0x1e,
    FAULT_STATUS = 0x1f,
    COMMAND = 0x23,
    BCD_DEVICE = 0x04, /* 16 bits */
    ROLE_DRP = 1u << 6,
    CC_RP = 1,
    CC_RD = 2,
    ROLES_RD = CC_RD << 2 | CC_RD,
    ROLES_RP = CC_RP << 2 | CC_RP, /* RP_VAL 0: the default current */
    CC_TOGGLING = 1u << 5,
    CC_TERM_RD = 1u << 4,
    POWER_UNINIT = 1u << 6,
    POWER_VBUS_PRESENT = 1u << 2,
    FAULT_RESET_TO_DEFAULT = 0x80,
    COMMAND_ENABLE_VBUS_DETECT = 0x33,
    COMMAND_SOURCE_VBUS = 0x77,
    COMMAND_STOP_SOURCE_VBUS = 0x66,
    COMMAND_LOOK_FOR_CONNECTION = 0x99,
    /* The charger's boost (bank 1 of Linux's mt6370 regmap, at PMU). */
    CHG_CTRL1 = 0x11,
    OPA_MODE = 1u << 0,
    CHG_STAT = 0x4a,
    BOOST_STAT = 1u << 3,
    POLL_US = 50000,
    BOOST_US = 20000,
    TRY_SINK_US = 150000, /* tDRPTry's longest */
};

/* tcpci_mt6370.c's mt6370_reg_init, in order; the first resets the
 * controller's own logic (1 ms), the last sets its idle timing (1 ms). */
static const uint8_t vendor_setup[][2] = {
    {0xa0, 0x01}, {0x81, 0x38}, {0x82, 0x82}, {0xba, 0xfc}, {0xbb, 0x50}, {0x9e, 0x8f},
    {0xa1, 0x05}, {0xa2, 0x04}, {0xa3, 0x4a}, {0xa4, 0x01}, {0x95, 0x01}, {0x80, 0x71},
    {0x9b, 0x3a},
};

enum state { UNKNOWN, ABSENT, POWERED, LOOKING, TRYING_SINK, CHECKING, SOURCING, RESTING };

static enum state state;
static uint64_t polled, try_until;
static unsigned gone;
static const char *problem;

static bool get(uint8_t device, uint8_t reg, uint8_t *value) {
    return gta7lite_i2c_transfer(GTA7LITE_I2C5, device, reg, false, value);
}

static bool put(uint8_t device, uint8_t reg, uint8_t value) {
    return gta7lite_i2c_transfer(GTA7LITE_I2C5, device, reg, true, &value);
}

static bool get16(uint8_t reg, uint16_t *value) {
    uint8_t low, high;
    if (!get(TCPC, reg, &low) || !get(TCPC, (uint8_t)(reg + 1), &high)) return false;
    *value = (uint16_t)(low | high << 8);
    return true;
}

static bool clear_alerts(void) { return put(TCPC, ALERT, 0xff) && put(TCPC, ALERT + 1, 0xff); }

static bool vbus_present(bool *present) {
    uint8_t power;
    if (!get(TCPC, POWER_STATUS, &power)) return false;
    *present = power & POWER_VBUS_PRESENT;
    return true;
}

/* tcpci_init with the MT6370's vendor sequence, then toggling from Rd. */
static bool look(void) {
    uint8_t power = POWER_UNINIT;
    for (uint64_t start = time_us(); time_us() - start < 100000;)
        if (get(TCPC, POWER_STATUS, &power) && !(power & POWER_UNINIT)) break;
    if (power & POWER_UNINIT) return false;
    uint16_t device;
    if (!put(TCPC, FAULT_STATUS, FAULT_RESET_TO_DEFAULT)) return false;
    for (unsigned i = 0; i < sizeof(vendor_setup) / sizeof(vendor_setup[0]); ++i) {
        if (!put(TCPC, vendor_setup[i][0], vendor_setup[i][1])) return false;
        if (i == 0 || i == sizeof(vendor_setup) / sizeof(vendor_setup[0]) - 1) delay_us(1000);
    }
    if (get16(BCD_DEVICE, &device) && device == 0x2170) (void)put(TCPC, FAULT_CONTROL, 0x80);
    return clear_alerts() && put(TCPC, POWER_STATUS_MASK, POWER_VBUS_PRESENT) &&
           put(TCPC, COMMAND, COMMAND_ENABLE_VBUS_DETECT) &&
           put(TCPC, ROLE_CONTROL, ROLE_DRP | ROLES_RD) &&
           put(TCPC, COMMAND, COMMAND_LOOK_FOR_CONNECTION);
}

static bool boost(bool on) {
    uint8_t control;
    if (!get(PMU, CHG_CTRL1, &control)) return false;
    control = on ? control | OPA_MODE : control & (uint8_t)~OPA_MODE;
    if (!put(PMU, CHG_CTRL1, control)) return false;
    (void)put(TCPC, COMMAND, on ? COMMAND_SOURCE_VBUS : COMMAND_STOP_SOURCE_VBUS);
    if (!on) return true;
    delay_us(BOOST_US);
    uint8_t status = 0;
    return get(PMU, CHG_CTRL1, &control) && (control & OPA_MODE) && get(PMU, CHG_STAT, &status) &&
           (status & BOOST_STAT);
}

/* A sink found: Rp held, VBUS on, the controller a host. */
static enum gta7lite_typec_change attach_sink(void) {
    bool vbus = true;
    if (!vbus_present(&vbus) || vbus) {
        problem = "external 5 V already present on USB-C VBUS";
        state = SOURCING;
        gone = 0;
        return GTA7LITE_TYPEC_NONE;
    }
    if (!put(TCPC, ROLE_CONTROL, ROLES_RP)) return GTA7LITE_TYPEC_NONE;
    if (!boost(true)) {
        (void)boost(false);
        problem = "its 5 V supply (the MT6370's boost) did not start";
        state = SOURCING;
        gone = 0;
        return GTA7LITE_TYPEC_NONE;
    }
    problem = 0;
    state = SOURCING;
    gone = 0;
    return GTA7LITE_TYPEC_SINK;
}

static enum gta7lite_typec_change detach_sink(void) {
    (void)boost(false);
    problem = 0;
    state = look() ? LOOKING : ABSENT;
    return GTA7LITE_TYPEC_GONE;
}

enum gta7lite_typec_change gta7lite_typec_poll(void) {
    uint64_t now = time_us();
    if (state == RESTING || state == ABSENT || (state != UNKNOWN && now - polled < POLL_US))
        return GTA7LITE_TYPEC_NONE;
    polled = now;
    bool present = false;
    if (state == UNKNOWN) {
        uint16_t vendor;
        if (!get16(VENDOR_ID, &vendor) || vendor != 0x29cf) {
            problem = "its USB-C controller did not answer";
            state = ABSENT;
            return GTA7LITE_TYPEC_NONE;
        }
        /* A boost left on by a restart while it hosted: off before VBUS is
         * read, or its own 5 V would keep the port as if a charger powered
         * it (as on the Redmi 2). */
        uint8_t control;
        if (get(PMU, CHG_CTRL1, &control) && (control & OPA_MODE)) (void)boost(false);
        /* A charger or computer powering the port keeps it as LK set it. */
        if (!vbus_present(&present)) return GTA7LITE_TYPEC_NONE;
        state = present ? POWERED : look() ? LOOKING : ABSENT;
        return GTA7LITE_TYPEC_NONE;
    }
    if (state == POWERED) {
        if (!vbus_present(&present)) return GTA7LITE_TYPEC_NONE;
        if (present) gone = 0;
        else if (++gone >= 2) {
            gone = 0;
            state = look() ? LOOKING : ABSENT;
        }
        return GTA7LITE_TYPEC_NONE;
    }
    uint8_t cc;
    if (!get(TCPC, CC_STATUS, &cc)) return GTA7LITE_TYPEC_NONE;
    unsigned cc1 = cc & 3, cc2 = (cc >> 2) & 3;
    if (state == LOOKING) {
        if (cc & CC_TOGGLING) return GTA7LITE_TYPEC_NONE;
        (void)clear_alerts();
        if (!(cc & CC_TERM_RD) && (cc1 == CC_RD || cc2 == CC_RD)) {
            /* Try.SNK, as the stock DT's try-sink role: Rd held a while, so
             * that a partner that can also be a source (a computer, a phone)
             * becomes one and powers the tablet; a keyboard stays a sink. */
            (void)put(TCPC, ROLE_CONTROL, ROLES_RD);
            try_until = now + TRY_SINK_US;
            state = TRYING_SINK;
            return GTA7LITE_TYPEC_NONE;
        }
        if ((cc & CC_TERM_RD) && (cc1 || cc2)) {
            /* A source: Rd held, the port left alone while it powers it. */
            (void)put(TCPC, ROLE_CONTROL, ROLES_RD);
            state = POWERED;
            gone = 0;
            return GTA7LITE_TYPEC_NONE;
        }
        /* Nothing, or only a cable's Ra: toggling again. */
        (void)put(TCPC, ROLE_CONTROL, ROLE_DRP | ROLES_RD);
        (void)put(TCPC, COMMAND, COMMAND_LOOK_FOR_CONNECTION);
        return GTA7LITE_TYPEC_NONE;
    }
    if (state == TRYING_SINK) {
        if (cc1 || cc2) {
            /* Rp: the partner is the source after all. */
            state = POWERED;
            gone = 0;
        } else if (now >= try_until) {
            (void)put(TCPC, ROLE_CONTROL, ROLES_RP);
            state = CHECKING;
        }
        return GTA7LITE_TYPEC_NONE;
    }
    if (state == CHECKING) {
        if (cc1 == CC_RD || cc2 == CC_RD) return attach_sink();
        state = look() ? LOOKING : ABSENT;
        return GTA7LITE_TYPEC_NONE;
    }
    /* SOURCING: holding Rp, the sink's Rd shows on one of the lines. */
    if (cc1 == CC_RD || cc2 == CC_RD) {
        gone = 0;
        return GTA7LITE_TYPEC_NONE;
    }
    if (++gone < 2) return GTA7LITE_TYPEC_NONE;
    return detach_sink();
}

void gta7lite_typec_standby(bool on) {
    if (on) {
        if (state == SOURCING) (void)boost(false);
        /* A sink only, as LK left it, until the screen is back. */
        if (state != UNKNOWN && state != ABSENT) (void)put(TCPC, ROLE_CONTROL, ROLES_RD);
        if (state != ABSENT) state = RESTING;
        problem = 0;
        return;
    }
    if (state == RESTING) state = UNKNOWN;
}

const char *gta7lite_typec_problem(void) { return problem; }
