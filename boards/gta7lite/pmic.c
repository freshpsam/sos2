#include "gta7lite.h"
#include "platform.h"
#include "system/clock.h"

/* The MT6357 PMIC behind MT6765's PMIC wrapper, which LK leaves running:
 * single 16-bit reads and writes through the AP's WACS2 channel (Linux's
 * drivers/soc/mediatek/mtk-pmic-wrap.c, pwrap_mt6765 with pmic_mt6357). The
 * MT6357's registers are Linux's (include/linux/mfd/mt6357/registers.h,
 * mt6397-core.c, rtc-mt6397.c, mtk-pmic-keys.c, mt6359-auxadc.c) and
 * MediaTek's own mt6357 drivers'. The only writes are the battery voltage's
 * measurement requests, the supplies' enables, audio.c's (the audio codec
 * and its clock buffer) and cpu_clock.c's (the CPUs' VPROC and VSRAM_PROC
 * levels). The battery's charger is the MT6370 (mt6370.c), left as LK
 * configured it: its software supervision (temperature, full charge, its
 * watchdog) is not done here, so the kernel only reports whether a charger
 * is connected and the MT6370 charging. */
enum {
    PWRAP = 0x1000d000,
    WACS2_EN = 0x09c,
    INIT_DONE2 = 0x0a0,
    WACS2_CMD = 0xc20,
    WACS2_RDATA = 0xc24, /* data [15:0], state machine [18:16] */
    WACS2_VLDCLR = 0xc28,
    WACS_IDLE = 0,
    WACS_WAIT_FOR_CLEAR = 6,
    WACS_INIT_DONE = 1 << 21,
    WACS_US = 10000,
    /* MT6357 */
    SWCID = 0x00a, /* MT6357_CHIP_ID in [15:8] */
    MT6357_CHIP_ID = 0x57,
    TOPSTATUS = 0x024,
    PWRKEY_DEB = 1 << 1, /* clear while the power key is held */
    HOMEKEY_DEB = 1 << 3, /* and while Volume Down is */
    RTC_TC_SEC = 0x592,  /* then minute, hour, day, weekday, month and year */
    AUXADC_ADC0 = 0x1088,
    ADC_READY = 1 << 15,
    AUXADC_RQST0 = 0x110e,
    BATADC_REQUEST = 1 << 0,
    CHR_TOP_CON0 = 0xa88,
    RGS_CHRDET = 1 << 4, /* a charger is connected */
    /* VUSB33: enable in CON0_0, the output's state in CON1 (as for the
     * VCN18 and VCN33 LDOs Wi-Fi uses). Its ramp is 264 us (mt6765.dts). */
    LDO_VUSB33_CON0_0 = 0x199c,
    LDO_VUSB33_CON1 = 0x19ac,
    LDO_EN = 1 << 0,
    LDO_DA_EN = 1 << 15,
    LDO_RAMP_US = 5000,
    /* The connectivity subsystem's supplies (consys_hw_vcn18_ctrl and
     * consys_hw_vcn28_ctrl in MediaTek's mt6765 WMT driver): VCN18, VCN33's
     * Bluetooth output at 3.3 V (VOSEL 1), and, as the subsystem has no
     * co-clock (WMT_SOC.cfg), VCN28 for its crystal under its own control. */
    LDO_VCN18_CON0 = 0x1a58,
    LDO_VCN18_CON1 = 0x1a66,
    LDO_VCN33_CON0_0 = 0x1b1c,
    LDO_VCN33_CON1 = 0x1b2c,
    VCN33_ANA_CON0 = 0x1c1c,
    VCN33_VOSEL = 3 << 8,
    VCN33_3V3 = 1 << 8,
    LDO_VCN28_CON0 = 0x1b88,
    LDO_VCN28_OP_EN_SET = 0x1b8c,
    LDO_VCN28_OP_CFG_CLR = 0x1b94,
    LDO_VCN28_CON1 = 0x1b96,
    VCN28_HW_MODE = 1 << 1,
    /* The power key sampled every 20 ms and taken once steady for 40 ms. */
    KEY_SAMPLE_US = 20000,
    KEY_STEADY_US = 40000,
    /* MT6765's keypad, scanning as LK leaves it. */
    KEYPAD = 0x10010000,
    KP_MEM1 = 0x04,
    KP_EN = 0x24,
    VOLUME_UP = 1 << 1
};

static bool attempted, ready;

static unsigned wacs_state(uint32_t rdata) { return rdata >> 16 & 7; }

/* Until the WACS2 state machine reaches `state`: microseconds at most. */
static bool wacs_wait(unsigned state, uint32_t *rdata) {
    uint64_t start = time_us();
    for (;;) {
        uint32_t value = mmio_read32(PWRAP + WACS2_RDATA);
        if (wacs_state(value) == state) {
            if (rdata) *rdata = value;
            return true;
        }
        if (time_us() - start >= WACS_US) return false;
    }
}

/* The channel free for an access. */
static bool wacs_idle(void) {
    if (!ready) return false;
    if (wacs_wait(WACS_IDLE, 0)) return true;
    /* A read whose result nobody took: release the channel, as pwrap_read16
     * does, and give up this access. */
    if (wacs_state(mmio_read32(PWRAP + WACS2_RDATA)) == WACS_WAIT_FOR_CLEAR)
        mmio_write32(PWRAP + WACS2_VLDCLR, 1);
    return false;
}

static bool pmic_read(uint16_t address, uint16_t *value) {
    if (!wacs_idle()) return false;
    mmio_write32(PWRAP + WACS2_CMD, (uint32_t)(address >> 1) << 16);
    uint32_t rdata;
    if (!wacs_wait(WACS_WAIT_FOR_CLEAR, &rdata)) return false;
    *value = (uint16_t)rdata;
    mmio_write32(PWRAP + WACS2_VLDCLR, 1);
    return true;
}

static bool pmic_write(uint16_t address, uint16_t value) {
    if (!wacs_idle()) return false;
    mmio_write32(PWRAP + WACS2_CMD, 1u << 31 | (uint32_t)(address >> 1) << 16 | value);
    return true;
}

static struct {
    uint64_t sampled, since;
    bool candidate, steady;
} key;

/* The wrapper as LK leaves it (its init done, WACS2 on) and an MT6357
 * behind it; then the power key's state, so that a key held through the
 * boot counts only once released and pressed again. */
bool gta7lite_pmic_init(void) {
    if (attempted) return ready;
    attempted = true;
    if (!mmio_read32(PWRAP + INIT_DONE2) || !mmio_read32(PWRAP + WACS2_EN) ||
        !(mmio_read32(PWRAP + WACS2_RDATA) & WACS_INIT_DONE))
        return false;
    ready = true;
    uint16_t id, status;
    if (!pmic_read(SWCID, &id) || (id >> 8) != MT6357_CHIP_ID || !pmic_read(TOPSTATUS, &status)) {
        ready = false;
        return false;
    }
    key.candidate = key.steady = !(status & PWRKEY_DEB);
    key.sampled = key.since = time_us();
    return true;
}

bool gta7lite_pmic_read(uint16_t address, uint16_t *value) {
    return gta7lite_pmic_init() && pmic_read(address, value);
}

bool gta7lite_pmic_update(uint16_t address, uint16_t value, uint16_t mask) {
    uint16_t old = 0;
    if (!gta7lite_pmic_init() || (mask != 0xffff && !pmic_read(address, &old))) return false;
    return pmic_write(address, (uint16_t)((old & ~mask) | (value & mask)));
}

/* An LDO on, its output confirmed within the ramp. */
static bool ldo_on(uint16_t con0, uint16_t con1) {
    uint16_t value;
    if (!pmic_read(con0, &value)) return false;
    if (!(value & LDO_EN) && !pmic_write(con0, value | LDO_EN)) return false;
    for (uint64_t start = time_us(); time_us() - start < LDO_RAMP_US;)
        if (pmic_read(con1, &value) && (value & LDO_DA_EN)) return true;
    return false;
}

/* MediaTek's mt_usb_init enables the regulator before the PHY starts. */
bool gta7lite_usb_supply(void) {
    return gta7lite_pmic_init() && ldo_on(LDO_VUSB33_CON0_0, LDO_VUSB33_CON1);
}

bool gta7lite_connsys_supplies(void) {
    return gta7lite_pmic_init() && ldo_on(LDO_VCN18_CON0, LDO_VCN18_CON1) &&
           gta7lite_pmic_update(VCN33_ANA_CON0, VCN33_3V3, VCN33_VOSEL) &&
           ldo_on(LDO_VCN33_CON0_0, LDO_VCN33_CON1);
}

bool gta7lite_connsys_crystal_supply(void) {
    return gta7lite_pmic_init() && pmic_write(LDO_VCN28_OP_EN_SET, VCN28_HW_MODE) &&
           pmic_write(LDO_VCN28_OP_CFG_CLR, VCN28_HW_MODE) &&
           ldo_on(LDO_VCN28_CON0, LDO_VCN28_CON1);
}

void gta7lite_connsys_supplies_off(void) {
    static const uint16_t ldos[] = {LDO_VCN28_CON0, LDO_VCN33_CON0_0, LDO_VCN18_CON0};
    for (unsigned i = 0; i < 3; ++i) (void)gta7lite_pmic_update(ldos[i], 0, LDO_EN);
}

bool gta7lite_power_key_pressed(void) {
    if (!gta7lite_pmic_init()) return false;
    uint64_t now = time_us();
    if (now - key.sampled < KEY_SAMPLE_US) return false;
    key.sampled = now;
    uint16_t status;
    if (!pmic_read(TOPSTATUS, &status)) return false;
    bool pressed = !(status & PWRKEY_DEB);
    if (pressed != key.candidate) {
        key.candidate = pressed;
        key.since = now;
        return false;
    }
    if (now - key.since < KEY_STEADY_US || pressed == key.steady) return false;
    key.steady = pressed;
    return pressed;
}

/* As Samsung's kernel reads the volume keys (drivers/input/keyboard/mediatek/
 * kpd.c and mtk-pmic-keys.c; the stock DT's kp node, whose key 1 is
 * KEY_VOLUMEUP, and mt6357keys, whose home key is KEY_VOLUMEDOWN): Volume Up
 * is the keypad's KPCOL0 (GPIO 93), whose bit in KP_MEM1 is clear while it is
 * held, Volume Down the MT6357's home key. */
int gta7lite_volume_held(void) {
    uint16_t status;
    bool up = (mmio_read32(KEYPAD + KP_EN) & 1) && !(mmio_read32(KEYPAD + KP_MEM1) & VOLUME_UP);
    bool down = gta7lite_pmic_read(TOPSTATUS, &status) && !(status & HOMEKEY_DEB);
    return up == down ? 0 : up ? 1 : -1;
}

/* The calendar registers, read again when the seconds rolled over meanwhile
 * (mtk_rtc_read_time); the year counts from 1968. */
bool gta7lite_rtc_read(uint32_t *seconds) {
    if (!gta7lite_pmic_init()) return false;
    uint16_t field[7], again;
    for (unsigned attempt = 0;; ++attempt) {
        for (unsigned i = 0; i < 7; ++i)
            if (!pmic_read((uint16_t)(RTC_TC_SEC + 2 * i), &field[i])) return false;
        if (!pmic_read(RTC_TC_SEC, &again)) return false;
        if ((again & 63) >= (field[0] & 63)) break;
        if (attempt == 2) return false;
    }
    return unix_time(1968 + (field[6] & 127), field[5] & 15, field[3] & 31, field[2] & 31,
                     field[1] & 63, field[0] & 63, seconds);
}

/* The battery's open-circuit voltage at each 5% of charge, from 100% down,
 * in mV: the stock DT's battery0_profile_t1 (25 C) for its 5064 mAh. */
static const uint16_t ocv[21] = {4383, 4322, 4264, 4205, 4149, 4096, 4047, 3997, 3958, 3902, 3862,
                                 3837, 3816, 3800, 3786, 3767, 3748, 3724, 3695, 3685, 3394};

/* The stock DT's gauge (mediatek,mt6357-gauge) gives the profile's 5064 mAh
 * and, from the cell to BATADC, its 0.105-0.129 ohm (0.12 at most charges,
 * 25 C), the meter's 0.075 ohm and a 0.01 ohm sense resistor
 * (FG_METER_RESISTANCE, R_FG_VALUE): 0.21 ohm new. A cell loses capacity
 * and gains resistance as it ages: simulated over use, video, standby,
 * charging and restarts on cells of 0.21-0.3 ohm and 4300-5064 mAh, 4600
 * mAh and 0.29 ohm kept the level within 1-4 points on average, where the
 * new cell's figures read an old one 7 points low. Standby's current and
 * the lightest awake load are the tablet's, measured; a charger's, a first
 * guess. */
const struct battery_cell gta7lite_battery_cell = {.ocv = ocv,
                                                   .capacity_mah = 4600,
                                                   .resistance_mohm = 290,
                                                   .standby_ma = 118,
                                                   .light_ma = 245,
                                                   .charge_ma = 1000};

/* BATADC: a measurement averaged over 128 samples, 10 us apart, then the
 * result's ready bit; 15 bits of 1.8 V behind a 3:1 divider. */
static bool battery_millivolts(unsigned *millivolts) {
    if (!pmic_write(AUXADC_RQST0, BATADC_REQUEST)) return false;
    uint64_t start = time_us();
    while (time_us() - start < 1280) { }
    uint16_t value = 0;
    bool done = false;
    while (!done && time_us() - start < 32000) {
        if (!pmic_read(AUXADC_ADC0, &value)) return false;
        done = value & ADC_READY;
    }
    (void)pmic_write(AUXADC_RQST0, 0);
    if (!done) return false;
    *millivolts = (unsigned)(value & 0x7fff) * 3 * 1800 / 32768;
    return true;
}

bool gta7lite_battery_read(struct battery_view *out) {
    if (!gta7lite_pmic_init()) return false;
    uint16_t detect;
    unsigned millivolts;
    if (!pmic_read(CHR_TOP_CON0, &detect) || !battery_millivolts(&millivolts) ||
        millivolts < 2500 || millivolts > 4700)
        return false;
    /* CHRDET sees VBUS, which the MT6370's own boost drives for a USB
     * device (mt6370.c): no charger then. A status that cannot be read
     * leaves the reading out, as the other boards' charger reads do: taken
     * as charging's end, it would count the battery full (battery.c). */
    bool vbus = detect & RGS_CHRDET;
    int status = vbus ? gta7lite_charger_status() : 0;
    if (status < 0) return false;
    bool charger = vbus && !(status & GTA7LITE_CHARGER_BOOST);
    *out = (struct battery_view){.available = true,
                                 .charger = charger,
                                 .charging = charger && GTA7LITE_CHARGER_STATE(status) == 1,
                                 .millivolts = millivolts};
    return true;
}
