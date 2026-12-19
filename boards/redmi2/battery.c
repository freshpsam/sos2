#include "redmi2_battery.h"
#include "qup_i2c.h"
#include "redmi2_power_hw.h"

/* WT88047: SMB1360 at 0x14 on BLSP1 QUP4 (GPIO14/15, mux 2), and the
 * PM8916's voltage ADC (VADC).
 * The level is counted from the battery's voltage (struct battery_cell,
 * kernel/protection/battery.c): the SMB1360 gauge's own level (MSYS_SOC)
 * stayed at 100% for hours on the handset, its readings refreshing rarely at
 * this phone's currents. The voltage is VPH_PWR, the supply the battery
 * feeds (the PM8916's own charger and BMS are off in the stock DT:
 * use-external-charger, disable-bms), converted as Linux's qcom-spmi-vadc.c
 * converts it.
 * The SMB1360 is only read: its shadow voltage, validating a live chip, its
 * charging status and its USB input; but for its OTG boost, which wakes it
 * and sets the boost's own limit while an OTG adapter is in
 * (redmi2_charger_wake, redmi2_otg_vbus), do not change charger limits,
 * calibration, OTP, shutdown or IRQ settings, nor reset the gauge: a reset
 * re-estimated its charge from the voltage of the moment, which a load
 * lowers, and its level then jumped between half and near empty.
 * Primary register/wiring references:
 * https://github.com/msm8916-mainline/linux/blob/wip/msm8916/7.0/drivers/power/supply/smb1360.c
 * https://github.com/msm8916-mainline/linux/blob/wip/msm8916/7.0/arch/arm64/boot/dts/qcom/msm8916-wingtech-wt88047.dts
 * https://github.com/torvalds/linux/blob/master/drivers/iio/adc/qcom-spmi-vadc.c
 * https://github.com/torvalds/linux/blob/master/drivers/clk/qcom/gcc-msm8916.c
 */
enum {
    SMB1360 = 0x14,
    STATUS_3 = 0x4b,
    REVISION = 0x4f,
    IRQ_E = 0x54, /* interrupt status; even bits live */
    VTG_NOW = 0x69,
    CHARGE_TYPE = 3 << 1, /* STATUS_3: none, pre, fast or taper */
    HOLD_OFF = 1 << 3,    /* STATUS_3 */
    USBIN_UV = 1 << 0,    /* IRQ_E: USB input under voltage, no charger */
    CFG_BATT_CHG_REG = 0x00,
    OTG_CURRENT = 3 << 3, /* CFG_BATT_CHG_REG: the boost's limit, 350, 550, 950 or 1500 mA */
    OTG_950MA = 2 << 3,
    SHDN_CTRL_REG = 0x1a,
    SHDN_CMD_USE = 1 << 1,      /* SHDN_CTRL_REG: CMD_IL_REG's SHDN_CMD shuts the chip down */
    SHDN_CMD_POLARITY = 1 << 2, /* SHDN_CTRL_REG: set, SHDN_CMD high shuts it; clear, low does */
    CMD_I2C_REG = 0x40,
    ALLOW_VOLATILE = 1 << 6, /* CMD_I2C_REG: configuration writes allowed */
    CMD_IL_REG = 0x41,       /* input limit and shutdown */
    SHDN_CMD = 1 << 7,
    CMD_CHG_REG = 0x42,
    CMD_OTG_EN = 1 << 0, /* CMD_CHG_REG: the OTG boost on VBUS */
};

/* The VADC (SID 0 at 0x3100): one polled conversion at a time, in normal
 * mode with both trims, decimation 512, no settling delay or averaging. */
enum {
    VADC = 0x031,
    VADC_STATUS1 = 0x08,
    VADC_MODE_CTL = 0x40,
    VADC_EN_CTL1 = 0x46,
    VADC_CH_SEL_CTL = 0x48,
    VADC_DIG_PARAM = 0x50,
    VADC_HW_SETTLE_DELAY = 0x51,
    VADC_CONV_REQ = 0x52,
    VADC_FAST_AVG_CTL = 0x5a,
    VADC_FAST_AVG_EN = 0x5b,
    VADC_DATA = 0x60,  /* 16 bits, low byte first */
    VADC_TRIMS = 3,    /* MODE_CTL: normal mode, ADC and AMUX trims */
    VADC_SET = 1 << 7, /* EN_CTL1 and CONV_REQ */
    VADC_EOC = 1,      /* STATUS1 & 3: converted, no request pending */
    VADC_USBIN = 0x00, /* USB_IN, through a 1:20 divider (Linux's qcom-spmi-vadc.c) */
    VADC_VSYS = 0x07,  /* VPH_PWR, through a 1:3 divider */
    VADC_REF_625MV = 0x09,
    VADC_REF_1250MV = 0x0a,
    VADC_MIN_CODE = 0x6000, /* Linux's valid result range */
    VADC_MAX_CODE = 0xa800,
    VADC_TIMEOUT_US = 20000,
};

/* The battery's open-circuit voltage at each 5% of charge, from 100% down,
 * in mV: Qualcomm's QRD SKUI profile of a 4.35 V, 2200 mAh cell like the
 * BM44 (batterydata-qrd-skui-4v35-2200mah.dtsi, 25 C), with 0% at its 3.4 V
 * cutoff, where the profile's own row is a 3.0 V floor. */
static const uint16_t ocv[21] = {4322, 4250, 4192, 4138, 4086, 4039, 3991, 3953, 3912, 3865, 3832,
                                 3810, 3793, 3778, 3768, 3756, 3733, 3700, 3682, 3602, 3400};

/* 2200 mAh, as the stock DT configures the SMB1360 gauge
 * (qcom,fg-batt-capacity-mah). The resistance from the cell to VPH_PWR:
 * Qualcomm's profiles of such 4.35 V QRD cells give 0.15-0.19 ohm, about
 * 10% more between 20% and 80% at 25 C, and 0.05 ohm more that loads of
 * seconds see, then the path to the PMIC; and a cell gains resistance as it
 * ages. Simulated over use, video, standby, charging and restarts, 0.3 ohm
 * kept the level within about 2 points on average of a new cell's charge
 * and of one at 0.35 ohm and 1700 mAh, where 0.25 ohm read an old cell 4-5
 * points low. The standby current is the whole phone's, measured; its
 * lightest awake load and a charger's current, estimates. */
const struct battery_cell redmi2_battery_cell = {.ocv = ocv,
                                                 .capacity_mah = 2200,
                                                 .resistance_mohm = 300,
                                                 .standby_ma = 6,
                                                 .light_ma = 160,
                                                 .charge_ma = 300};

static uint32_t read32(uintptr_t p) {
    uint32_t value = mmio_read32(p);
    barrier();
    return value;
}

static void write32(uintptr_t p, uint32_t value) {
    barrier();
    mmio_write32(p, value);
    barrier();
}
static struct qup_i2c bus = {.base = 0x078b8000};
/* The boost's command bit, as last set (redmi2_otg_vbus). */
static bool otg_on;

static bool wait_bits(uintptr_t address, uint32_t mask, uint32_t value) {
    uint64_t start = time_us();
    for (unsigned i = 0; i < 100000; ++i) {
        if ((read32(address) & mask) == value) return true;
        if (time_us() - start >= 1000) break;
    }
    return false;
}

static bool prepare(void) {
    /* Add the shared AHB vote, preserving every other consumer's bits. */
    write32(0x01845004, read32(0x01845004) | (1u << 10));
    if (!(read32(0x01845004) & (1u << 10)) || !wait_bits(0x01801008, 1u << 31, 0)) return false;
    const unsigned source_mask = 0x1f | (7 << 8) | (3 << 12) | (1 << 20);
    write32(0x01805004, (read32(0x01805004) & ~source_mask) | 1); /* XO /1, 19.2 MHz */
    write32(0x01805000, read32(0x01805000) | 1);
    if (!wait_bits(0x01805000, 1, 0) || (read32(0x01805004) & source_mask) != 1) return false;
    write32(0x01805020, read32(0x01805020) | 1);
    if (!(read32(0x01805020) & 1) || !wait_bits(0x01805020, 1u << 31, 0)) return false;
    for (unsigned pin = 14; pin <= 15; ++pin) {
        uintptr_t address = 0x01000000 + pin * 0x1000;
        write32(address, (read32(address) & ~0x3ffu) | (2u << 2));
        if ((read32(address) & 0x3ffu) != (2u << 2)) return false;
    }
    return qup_i2c_init(&bus);
}

static bool read8(uint8_t reg, uint8_t *value) {
    return qup_i2c_read(&bus, SMB1360, reg, value, 1);
}

static bool vadc_write(uint8_t reg, uint8_t value) {
    return redmi2_power_hw_write(VADC, reg, value);
}

static bool vadc_read(uint8_t reg, uint8_t *value) {
    return redmi2_power_hw_read(VADC, reg, value);
}

/* One channel's raw result; the ADC is off again afterwards. Checked: only a
 * result in Linux's valid range (a channel near 0 V reads below it). */
static bool convert_code(uint8_t channel, unsigned *code, bool checked) {
    uint8_t status = 0, low, high;
    bool done = vadc_write(VADC_MODE_CTL, VADC_TRIMS) && vadc_write(VADC_CH_SEL_CTL, channel) &&
                vadc_write(VADC_DIG_PARAM, 0) && vadc_write(VADC_HW_SETTLE_DELAY, 0) &&
                vadc_write(VADC_FAST_AVG_CTL, 0) && vadc_write(VADC_FAST_AVG_EN, 0) &&
                vadc_write(VADC_EN_CTL1, VADC_SET) && vadc_write(VADC_CONV_REQ, VADC_SET);
    for (uint64_t start = time_us(); done && (status & 3) != VADC_EOC;)
        done = vadc_read(VADC_STATUS1, &status) && time_us() - start < VADC_TIMEOUT_US;
    done = done && vadc_read(VADC_DATA, &low) && vadc_read(VADC_DATA + 1, &high);
    (void)vadc_write(VADC_EN_CTL1, 0);
    if (!done) return false;
    *code = low | (unsigned)high << 8;
    return !checked || (*code >= VADC_MIN_CODE && *code <= VADC_MAX_CODE);
}

static bool convert(uint8_t channel, unsigned *code) { return convert_code(channel, code, true); }

/* VPH_PWR in mV, calibrated against the ADC's 0.625 V and 1.25 V references
 * as Linux calibrates an absolute channel, then times its 1:3 divider. */
static bool vph_millivolts(unsigned *millivolts) {
    unsigned low, high, code;
    if (!convert(VADC_REF_625MV, &low) || !convert(VADC_REF_1250MV, &high) || high <= low ||
        !convert(VADC_VSYS, &code))
        return false;
    int64_t microvolts = 625000 + ((int64_t)code - low) * 625000 / (int64_t)(high - low);
    unsigned value = microvolts > 0 ? (unsigned)((microvolts * 3 + 500) / 1000) : 0;
    if (value < 2500 || value > 4700) return false;
    *millivolts = value;
    return true;
}

bool redmi2_battery_read(struct battery_view *out) {
    if (!out || (!bus.ready && !prepare())) return false;
    uint8_t revision, status, input, voltage[2];
    if (!read8(REVISION, &revision) || revision == 0xff ||
        !qup_i2c_read(&bus, SMB1360, VTG_NOW, voltage, 2) || !read8(STATUS_3, &status) ||
        !read8(IRQ_E, &input))
        return false;
    /* A missing/uninitialized gauge can return a flat 0/0xff register bank.
     * Validate a live shadow voltage before publishing its state. */
    unsigned raw = voltage[0] | (unsigned)voltage[1] << 8, shadow = raw * 5000u / 32767u,
             millivolts;
    if (shadow < 2000 || shadow > 5000 || !vph_millivolts(&millivolts)) return false;
    /* A charger is its live USB input, as the drivers report online; not
     * the boost's own 5 V there. */
    bool charger = !(input & USBIN_UV) && !otg_on;
    *out =
        (struct battery_view){.available = true,
                              .charger = charger,
                              .charging = charger && (status & CHARGE_TYPE) && !(status & HOLD_OFF),
                              .millivolts = millivolts};
    return true;
}

bool redmi2_usb_input(bool *present) {
    uint8_t input;
    if ((!bus.ready && !prepare()) || !read8(IRQ_E, &input)) return false;
    *present = !(input & USBIN_UV);
    return true;
}

/* A register's mask bits set to value, true once they read back so. */
static bool update8(uint8_t reg, uint8_t mask, uint8_t value) {
    uint8_t now;
    if (!read8(reg, &now)) return false;
    uint8_t want = (uint8_t)((now & ~mask) | (value & mask));
    if (want != now && !qup_i2c_write(&bus, SMB1360, reg, want)) return false;
    return read8(reg, &now) && (now & mask) == (value & mask);
}

static bool woken;
static uint8_t shutdown_bit;

/* Before the boost, as both Linux drivers' smb1360_hw_init brings the chip
 * up at every boot: configuration writes allowed, the chip out of a command
 * shutdown (SHDN_CTRL_REG says whether CMD_IL_REG's SHDN_CMD shuts it down,
 * and at which level; the stock DT's shdn-after-pwroff leaves it shut down
 * at Android's power-off, and nothing here woke it before), and the boost's
 * limit at the stock DT's 950 mA (qcom,otg-batt-curr-limit), which only the
 * boost uses. The limit is tried, not required. Not woken: a shutdown this
 * undid is redone, so the chip runs as before the adapter. */
bool redmi2_charger_wake(bool wake) {
    if (!bus.ready && !prepare()) return false;
    if (!wake) {
        if (!woken) return true;
        woken = false;
        return update8(CMD_IL_REG, SHDN_CMD, shutdown_bit);
    }
    uint8_t control, command;
    (void)update8(CMD_I2C_REG, ALLOW_VOLATILE, ALLOW_VOLATILE);
    if (!read8(SHDN_CTRL_REG, &control) || !read8(CMD_IL_REG, &command)) return false;
    uint8_t running = control & SHDN_CMD_POLARITY ? 0 : SHDN_CMD;
    if ((control & SHDN_CMD_USE) && (command & SHDN_CMD) != running) {
        shutdown_bit = command & SHDN_CMD;
        woken = true;
        if (!update8(CMD_IL_REG, SHDN_CMD, running)) return false;
    }
    (void)update8(CFG_BATT_CHG_REG, OTG_CURRENT, OTG_950MA);
    return true;
}

/* The SMB1360's boost onto VBUS for a USB device in an OTG adapter
 * (smb1360.c's usb_otg_vbus regulator: CMD_CHG_REG's CMD_OTG_EN_BIT): on or
 * off, true once the bit reads back so. */
bool redmi2_otg_vbus(bool on) {
    if (!bus.ready && !prepare()) return false;
    bool done = update8(CMD_CHG_REG, CMD_OTG_EN, on ? CMD_OTG_EN : 0);
    if (done) otg_on = on;
    else if (on) otg_on = true;
    return done;
}

bool redmi2_vbus_millivolts(unsigned *millivolts) {
    unsigned low, high, code;
    if (!convert(VADC_REF_625MV, &low) || !convert(VADC_REF_1250MV, &high) || high <= low ||
        !convert_code(VADC_USBIN, &code, false))
        return false;
    int64_t microvolts = 625000 + ((int64_t)code - low) * 625000 / (int64_t)(high - low);
    *millivolts = microvolts > 0 ? (unsigned)((microvolts * 20 + 500) / 1000) : 0;
    return true;
}
