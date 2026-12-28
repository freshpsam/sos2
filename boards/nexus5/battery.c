#include "nexus5.h"
#include "desktop/battery.h"
#include "platform.h"
#include "qcom/qup_i2c.h"

/* The battery, as Google's msm8974-hammerhead device tree wires it: a
 * MAX17048 fuel gauge at 0x36 and a BQ24192 charger at 0x6b on BLSP1 QUP1
 * (GPIO2 SDA, GPIO3 SCL) at 100 kHz. Both are only read, as the Redmi 2's
 * gauge is: the gauge's cell voltage, which must be a live one before its
 * level counts, and its level; the charger's system status. The level is
 * the stock driver's (max17048_battery.c): the gauge's state of charge
 * scaled from its empty point (1.0 %) to its full one (97.0 %), the device
 * tree's empty-soc and full-soc. The phone's gauge counts its state of
 * charge in half the datasheet's steps (Linux's hammerhead device tree:
 * maxim,double-soc): it read 193.2 % at 4.29 V. */
enum {
    GAUGE = 0x36,
    VCELL = 0x02, /* 78.125 uV (5/64 mV) a unit, big-endian */
    SOC = 0x04,   /* 1/512 % a unit here, big-endian */
    EMPTY_TENTHS = 10,
    FULL_TENTHS = 970,
    CHARGER = 0x6b,
    POWER_ON_CONFIG = 0x01, /* REG01 */
    REGISTER_RESET = 1 << 7,
    WATCHDOG_RESET = 1 << 6,
    CHG_CONFIG = 3 << 4,
    CHG_CONFIG_CHARGE = 1 << 4,
    CHG_CONFIG_OTG = 2 << 4,
    SYSTEM_STATUS = 0x08,
    VBUS_STAT = 3 << 6,
    VBUS_OTG = 3 << 6,
    FAULT = 0x09, /* latched: a read clears it */
    BOOST_FAULT = 1 << 6,
    BOOST_US = 20000,
    POWER_GOOD = 1 << 2,
    CHARGE_STATE = 3 << 4, /* not charging, pre-charging, fast charging, done */
    PRE_CHARGING = 1 << 4,
    FAST_CHARGING = 2 << 4,
    SDA = 2,
    SCL = 3,
};

static struct qup_i2c bus = {.base = 0xf9923000, .khz = 100};

static bool charger_read(uint8_t reg, uint8_t *value) {
    return nexus5_i2c_start(&bus, SDA, SCL) && qup_i2c_read(&bus, CHARGER, reg, value, 1);
}

/* Power from outside: not the boost's own VBUS while it powers a USB device. */
static bool powered(uint8_t status) {
    return (status & POWER_GOOD) && (status & VBUS_STAT) != VBUS_OTG;
}

bool nexus5_battery_read(struct battery_view *out) {
    uint8_t voltage[2], charge[2], status;
    if (!nexus5_i2c_start(&bus, SDA, SCL) || !qup_i2c_read(&bus, GAUGE, VCELL, voltage, 2) ||
        !qup_i2c_read(&bus, GAUGE, SOC, charge, 2) || !charger_read(SYSTEM_STATUS, &status))
        return false;
    unsigned millivolts = ((unsigned)voltage[0] << 8 | voltage[1]) * 5u / 64u;
    if (millivolts < 2500 || millivolts > 4600) return false;
    unsigned tenths = ((unsigned)charge[0] << 8 | charge[1]) * 10u / 512u;
    unsigned percent = tenths <= EMPTY_TENTHS ? 0
                       : tenths >= FULL_TENTHS
                           ? 100
                           : (tenths - EMPTY_TENTHS) * 100u / (FULL_TENTHS - EMPTY_TENTHS);
    unsigned state = status & CHARGE_STATE;
    bool charger = powered(status);
    *out = (struct battery_view){.available = true,
                                 .charger = charger,
                                 .charging =
                                     charger && (state == PRE_CHARGING || state == FAST_CHARGING),
                                 .percent = percent};
    return true;
}

/* REG01 with the bits of mask changed to value, never its register reset,
 * and the watchdog's timer restarted. */
static bool power_on_config(uint8_t mask, uint8_t value) {
    uint8_t config;
    return charger_read(POWER_ON_CONFIG, &config) &&
           qup_i2c_write(&bus, CHARGER, POWER_ON_CONFIG,
                         (uint8_t)((config & ~(REGISTER_RESET | mask)) | value | WATCHDOG_RESET));
}

bool nexus5_otg_vbus(bool on) {
    if (!power_on_config(CHG_CONFIG, on ? CHG_CONFIG_OTG : CHG_CONFIG_CHARGE)) return false;
    if (!on) return true;
    delay_us(BOOST_US);
    uint8_t status, fault;
    (void)qup_i2c_read(&bus, CHARGER, FAULT, &fault, 1); /* what came before */
    return qup_i2c_read(&bus, CHARGER, SYSTEM_STATUS, &status, 1) &&
           (status & VBUS_STAT) == VBUS_OTG && qup_i2c_read(&bus, CHARGER, FAULT, &fault, 1) &&
           !(fault & BOOST_FAULT);
}

void nexus5_otg_clear(void) {
    uint8_t config;
    if (charger_read(POWER_ON_CONFIG, &config) && (config & CHG_CONFIG) == CHG_CONFIG_OTG)
        (void)power_on_config(CHG_CONFIG, CHG_CONFIG_CHARGE);
}

bool nexus5_usb_input(bool *present) {
    uint8_t status;
    if (!charger_read(SYSTEM_STATUS, &status)) return false;
    *present = powered(status);
    return true;
}

void nexus5_otg_kick(void) {
    if (bus.ready) (void)power_on_config(0, 0);
}
