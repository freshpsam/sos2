#include "redmi2.h"
#include "board.h"
#include "qcom/scm.h"
#include "qcom/io.h"

/* The power key and the backlight, through the PM8916 (pmic.c).
 * Original implementation from primary hardware descriptions:
 * WT88047 wiring, pinned vendor kernel (MPP4/DTEST1 and PWM panel variants):
 * https://github.com/LineageOS/android_kernel_wingtech_msm8916/blob/beb5692ed25808aebce7b57e318cf8bd33e645d8/arch/arm/boot/dts/qcom/wt88047/msm8916-wt88047.dtsi
 * lk2nd 23.1 target/msm8916/target_display.c, dev/pmic/pm8x41/pm_pwm.c,
 * dev/pmic/pm8x41/include/pm_pwm.h, dev/pmic/pm8x41/pm8x41.c:
 * https://github.com/msm8916-mainline/lk2nd/tree/23.1
 * Linux drivers/{spmi/spmi-pmic-arb.c,input/misc/pm8941-pwrkey.c,
 * pinctrl/qcom/pinctrl-spmi-mpp.c,leds/rgb/leds-qcom-lpg.c}:
 * https://github.com/torvalds/linux/tree/master/drivers
 *
 * This is PWM through PM8916 MPP4, NOT WLED. Continuous-splash firmware owns
 * panel initialization. Keep its duty, frequency, DTEST routing and supply
 * configuration; gate two enable bits and re-latch the saved PWM duty on wake.
 * No panel clock or shared rail is disabled.
 *
 * PWM re-enable requires rewriting duty AFTER enable, then SYNC, even when
 * the duty register values have not changed (documented LPG hardware bug):
 * https://github.com/LineageOS/android_kernel_wingtech_msm8916/blob/beb5692ed25808aebce7b57e318cf8bd33e645d8/drivers/pwm/pwm-qpnp.c#L1112-L1157
 * The same file's qpnp_lpg_save_pwm_value() applies PWM-only subtype SYNC.
 */
enum {
    PON = 0x008,
    MPP4 = 0x0a3,
    PWM = 0x1bc,
    TYPE = 4,
    SUBTYPE = 5,
    RT_STATUS = 0x10,
    MODE = 0x40,
    CLOCK_VIN = 0x41,
    VALUE_LOW = 0x44,
    VALUE_HIGH = 0x45,
    ENABLE = 0x46,
    SYNC = 0x47,
    ENABLE_BIT = 0x80,
    /* Interrupts, v2 arbiter (Linux spmi-pmic-arb.c): the ownership table in
     * its configuration block; per APID, the accumulator enable, status and
     * clear; this processor's (owner 0) accumulated status. */
    ARB_CNFG = 0x0200a000,
    OWNER_TABLE = 0x700,
    ARB_INTR = 0x03800000,
    APID_STRIDE = 0x1000,
    ACC_ENABLE = 0,
    IRQ_STATUS = 4,
    IRQ_CLEAR = 8,
    OWNER_ACC = 0x100000,
    /* PMIC peripheral interrupt registers; the power key is PON interrupt 0. */
    INT_SET_TYPE = 0x11,
    INT_POLARITY_HIGH = 0x12,
    INT_POLARITY_LOW = 0x13,
    INT_LATCHED_CLR = 0x14,
    INT_EN_SET = 0x15,
    INT_EN_CLR = 0x16,
    INT_LATCHED_STS = 0x18,
    KEY_IRQ = 1,
    /* PS_HOLD's reset: its type and whether it is on; and PS_HOLD. */
    PS_HOLD_RESET_CTL = 0x5a,
    PS_HOLD_RESET_CTL2 = 0x5b,
    HARD_RESET = 7,
    PS_HOLD = 0x004ab000,
    ARBITER_IRQ = 32 + 190, /* the SPMI arbiter's interrupt for this processor */
    SAMPLE_US = 10000,
    DEBOUNCE_US = 20000,
    RETRY_US = 1000000,
    MAX_FAILURES = 3,
    MAX_RESTORE_ATTEMPTS = 3,
};

static uint8_t saved_mpp_enable, saved_pwm_enable, saved_mpp_mode;
static uint8_t saved_duty_low, saved_duty_high, duty_low_mask;
static bool ready, awake, candidate, stable, wait_release, restore_pending, key_irq;
static unsigned failures, restore_attempts;
static uint64_t last_sample, candidate_since, last_restore;

static bool set_enable(unsigned ppid, uint8_t saved) {
    uint8_t before, after;
    if (!redmi2_pmic_read(ppid, ENABLE, &before)) return false;
    uint8_t desired = (before & ~ENABLE_BIT) | (saved & ENABLE_BIT);
    if (desired != before && !redmi2_pmic_write(ppid, ENABLE, desired)) return false;
    return redmi2_pmic_read(ppid, ENABLE, &after) && after == desired;
}

static bool rewrite_duty(uint8_t reg, uint8_t mask, uint8_t saved) {
    uint8_t before, after;
    if (!redmi2_pmic_read(PWM, reg, &before)) return false;
    uint8_t desired = (before & ~mask) | (saved & mask);
    /* The write itself is required by the erratum; equality is not a reason
     * to skip it. Preserve reserved bits, including the unused 6-bit PWM bits. */
    return redmi2_pmic_write(PWM, reg, desired) && redmi2_pmic_read(PWM, reg, &after) &&
           after == desired;
}

/* Enable -> forced duty rewrite -> SYNC -> MPP4. Register enable readback
 * alone cannot prove that the PWM output resumed. SYNC is a command strobe
 * and may self-clear: its transfer is checked, not its value. Still attempt
 * MPP4 after a PWM failure; the caller retries. MPP4's route first, in case
 * standby drove it low. */
static bool backlight_on(void) {
    bool pwm_ok = set_enable(PWM, saved_pwm_enable) &&
                  rewrite_duty(VALUE_LOW, duty_low_mask, saved_duty_low) &&
                  rewrite_duty(VALUE_HIGH, 1, saved_duty_high) && redmi2_pmic_write(PWM, SYNC, 1);
    uint8_t mode;
    bool mpp_ok = redmi2_pmic_read(MPP4, MODE, &mode);
    if (mpp_ok && mode != saved_mpp_mode) mpp_ok = redmi2_pmic_write(MPP4, MODE, saved_mpp_mode);
    return set_enable(MPP4, saved_mpp_enable) && mpp_ok && pwm_ok;
}

/* Lk2nd's off order, preserving all other bits: false, with the backlight
 * put back, if it did not take. Then MPP4, the backlight driver's enable,
 * driven low instead of left undriven, as the vendor kernel leaves it (the
 * LPG off, the MPP still enabled): a digital output (1) of a constant (0),
 * not inverted. The backlight is off either way. */
static bool backlight_off(void) {
    if (!set_enable(PWM, 0) || !set_enable(MPP4, 0)) {
        (void)backlight_on();
        return false;
    }
    (void)(redmi2_pmic_write(MPP4, MODE, 0x10) && redmi2_pmic_write(MPP4, ENABLE, ENABLE_BIT));
    return true;
}

static bool read_key(bool *pressed) {
    uint8_t status;
    if (!redmi2_pmic_read(PON, RT_STATUS, &status)) return false;
    *pressed = status & 1; /* PON_KPDPWR_N_SET means pressed, not released. */
    return true;
}

/* The inherited backlight as lk2nd leaves it, live, with what restores it. */
static bool backlight_init(void) {
    uint8_t type, subtype, vin, pwm_subtype, clock;
    if (!redmi2_pmic_read(MPP4, TYPE, &type) || !redmi2_pmic_read(MPP4, SUBTYPE, &subtype) ||
        !redmi2_pmic_read(MPP4, MODE, &saved_mpp_mode) ||
        !redmi2_pmic_read(MPP4, CLOCK_VIN, &vin) ||
        !redmi2_pmic_read(MPP4, ENABLE, &saved_mpp_enable) ||
        !redmi2_pmic_read(PWM, SUBTYPE, &pwm_subtype) ||
        !redmi2_pmic_read(PWM, CLOCK_VIN, &clock) ||
        !redmi2_pmic_read(PWM, VALUE_LOW, &saved_duty_low) ||
        !redmi2_pmic_read(PWM, VALUE_HIGH, &saved_duty_high) ||
        !redmi2_pmic_read(PWM, ENABLE, &saved_pwm_enable))
        return false;
    if (type != 0x11 || !((subtype >= 3 && subtype <= 7) || subtype == 0x0f))
        return false; /* unsupported PM8916 MPP4 type/subtype */
    /* Digital output (1), DTEST1 (4<<1), non-inverted, VIN0. */
    if ((saved_mpp_mode & 0x7f) != 0x18 || (vin & 7) != 0)
        return false; /* inherited MPP4 backlight route differs */
    if (pwm_subtype != 0x0b) return false; /* unsupported PM8916 PWM subtype */
    duty_low_mask = clock & 4 ? 0xff : 0x3f;
    bool duty = (saved_duty_low & duty_low_mask) || ((clock & 4) && (saved_duty_high & 1));
    return (clock & 3) && duty && (saved_mpp_enable & saved_pwm_enable & ENABLE_BIT);
}

/* As Linux sets the power key's interrupt up (spmi-pmic-arb.c qpnpint_*,
 * pm8941-pwrkey.c: both edges): only if this processor owns it; disabled and
 * cleared, edge-triggered on both polarities, the arbiter's accumulator on,
 * then cleared again and enabled in the PMIC. */
static bool arm_key_irq(void) {
    unsigned channel = (unsigned)redmi2_pmic_channel(PON);
    if (read32(ARB_CNFG + OWNER_TABLE + 4 * channel) & 7)
        return false; /* the power key's interrupt belongs to another processor */
    uint8_t type, high, low;
    if (!redmi2_pmic_write(PON, INT_EN_CLR, KEY_IRQ) ||
        !redmi2_pmic_write(PON, INT_LATCHED_CLR, KEY_IRQ) ||
        !redmi2_pmic_read(PON, INT_SET_TYPE, &type) ||
        !redmi2_pmic_read(PON, INT_POLARITY_HIGH, &high) ||
        !redmi2_pmic_read(PON, INT_POLARITY_LOW, &low) ||
        !redmi2_pmic_write(PON, INT_SET_TYPE, type | KEY_IRQ) ||
        !redmi2_pmic_write(PON, INT_POLARITY_HIGH, high | KEY_IRQ) ||
        !redmi2_pmic_write(PON, INT_POLARITY_LOW, low | KEY_IRQ))
        return false;
    write32(ARB_INTR + APID_STRIDE * channel + ACC_ENABLE, 1);
    return redmi2_pmic_write(PON, INT_LATCHED_CLR, KEY_IRQ) &&
           redmi2_pmic_write(PON, INT_EN_SET, KEY_IRQ);
}

static bool rearm_key_irq(void) {
    unsigned key = (unsigned)redmi2_pmic_channel(PON);
    /* Another peripheral interrupt of this processor's would hold the shared
     * line up: nothing here handles one, so its accumulator goes off. */
    for (unsigned n = 0; n < REDMI2_PMIC_CHANNELS / 32; ++n) {
        uint32_t pending = read32(ARB_INTR + OWNER_ACC + 4 * n);
        for (unsigned bit = 0; bit < 32; ++bit)
            if ((pending & (1u << bit)) && 32 * n + bit != key)
                write32(ARB_INTR + APID_STRIDE * (32 * n + bit) + ACC_ENABLE, 0);
    }
    /* Linux's qpnpint_irq_ack: the arbiter's copy, then the PMIC's latch
     * (the key's always, in case the arbiter missed it). */
    uintptr_t pon = ARB_INTR + APID_STRIDE * key;
    uint32_t latched = read32(pon + IRQ_STATUS) & 0xff;
    if (latched) write32(pon + IRQ_CLEAR, latched);
    return redmi2_pmic_write(PON, INT_LATCHED_CLR, (uint8_t)(latched | KEY_IRQ));
}

void redmi2_power_init(void) {
    awake = wait_release = true;
    if (!read_key(&candidate) || !backlight_init() || !read_key(&candidate)) return;
    last_sample = candidate_since = time_us();
    wait_release = candidate;
    ready = true;
    key_irq = arm_key_irq();
}

/* A failed key transport must not strand the normal input loop asleep. All
 * transactions and the three restoration attempts are bounded. */
static enum board_power fail_awake(bool restore) {
    bool was_awake = awake;
    ready = false;
    awake = true;
    if (restore) {
        restore_attempts = 1;
        restore_pending = !backlight_on();
        last_restore = time_us();
    }
    return was_awake ? BOARD_POWER_NONE : BOARD_POWER_SCREEN_ON;
}

unsigned redmi2_power_key_irq(void) { return ready && key_irq ? ARBITER_IRQ : 0; }

bool redmi2_power_key_latched(void) {
    if (!ready || !key_irq) return false;
    unsigned channel = (unsigned)redmi2_pmic_channel(PON);
    if (read32(ARB_INTR + APID_STRIDE * channel + IRQ_STATUS) & KEY_IRQ) return true;
    uint8_t latched;
    return redmi2_pmic_read(PON, INT_LATCHED_STS, &latched) && (latched & KEY_IRQ);
}

void redmi2_power_key_missed(void) {
    key_irq = false; /* standby polls the key every 20 ms from now on */
}

bool redmi2_power_quiet(void) {
    if (!ready || !key_irq || last_sample - candidate_since < DEBOUNCE_US) return false;
    /* An edge between the last sample and the rearm is in the key's state. */
    bool pressed;
    return rearm_key_irq() && read_key(&pressed) && pressed == candidate;
}

bool redmi2_power_screen_on(void) { return awake; }

/* The backlight switched and the state flipped, as a press does. */
static enum board_power toggle(void) {
    if (!(awake ? backlight_off() : backlight_on())) return fail_awake(true);
    awake = !awake;
    return awake ? BOARD_POWER_SCREEN_ON : BOARD_POWER_SCREEN_OFF;
}

enum board_power board_power_poll(void) {
    uint64_t now = time_us();
    if (!ready) {
        if (restore_pending && now - last_restore >= RETRY_US) {
            restore_pending = !backlight_on() && ++restore_attempts < MAX_RESTORE_ATTEMPTS;
            last_restore = time_us();
        }
        return BOARD_POWER_NONE;
    }
    if (now - last_sample < SAMPLE_US) return BOARD_POWER_NONE;
    bool pressed, read_ok = read_key(&pressed);
    last_sample = time_us();
    if (!read_ok) {
        /* An uncertain key sample cannot complete a press or release. */
        wait_release = true;
        candidate_since = last_sample;
        return ++failures >= MAX_FAILURES ? fail_awake(!awake) : BOARD_POWER_NONE;
    }
    failures = 0;
    if (pressed != candidate) {
        candidate = pressed;
        candidate_since = last_sample;
        return BOARD_POWER_NONE;
    }
    if (last_sample - candidate_since < DEBOUNCE_US) return BOARD_POWER_NONE;
    if (wait_release) {
        if (!pressed) wait_release = stable = false;
        return BOARD_POWER_NONE;
    }
    if (pressed == stable) return BOARD_POWER_NONE;
    stable = pressed;
    return pressed ? toggle() : BOARD_POWER_NONE;
}

/* lk2nd's reboot_device and pm8x41_reset_configure (platform/msm_shared/
 * reboot.c, dev/pmic/pm8x41/pm8x41.c at 3e86db9): PS_HOLD's reset off in the
 * PM8916's PON (PS_HOLD_RESET_CTL2, 0x85b), 300 us, its type a hard reset
 * (PS_HOLD_RESET_CTL, 0x85a = 7), on again (bit 7), the PMIC arbiter halted
 * through the secure monitor, then PS_HOLD low (MPM2_MPM_PS_HOLD,
 * 0x004ab000). A hard reset powers the phone down and up again, like a cold
 * boot. */
void redmi2_power_restart(void) {
    if (!redmi2_pmic_write(PON, PS_HOLD_RESET_CTL2, 0)) return;
    delay_us(300);
    if (!redmi2_pmic_write(PON, PS_HOLD_RESET_CTL, HARD_RESET) ||
        !redmi2_pmic_write(PON, PS_HOLD_RESET_CTL2, ENABLE_BIT))
        return;
    qcom_scm_halt_pmic_arbiter();
    write32(PS_HOLD, 0);
    delay_us(2000000);
}
