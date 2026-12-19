#include "redmi2_cpu_clock.h"
#include "redmi2_power_hw.h"
#include "redmi2_wifi.h"
#include "cpu_load.h"
#include "platform.h"

/* The A53 cluster clock, from Linux v6.6 drivers/clk/qcom: apcs-msm8916.c puts
 * its mux at APCS + 0x50 (APCS at 0x0b011000, msm8916.dtsi): CMD_RCGR, then
 * CFG_RCGR with the source in bits 10:8 (4 = GPLL0, 5 = the A53 PLL) and a
 * half-integer divider in bits 4:0 (value 2d - 1 divides by d).
 * clk-regmap-mux-div.c changes it by writing CFG_RCGR, setting CMD_RCGR's
 * UPDATE bit and waiting up to 500 us for the bit to clear; a set DIRTY_CFG
 * bit means another change is pending. Linux lists 200 MHz (GPLL0's 800 MHz
 * / 4) as the CPUs' lowest operating point. GPLL0 is voted on, as
 * gcc-msm8916.c's gpll0_vote does (bit 0 at 0x01845000, active bit 17 at
 * 0x0182101c), and the vote stays: it is shared with storage, touch, the GPU
 * and Wi-Fi. The generic timer runs from the 19.2 MHz crystal, so time keeping
 * is unaffected. lk2nd leaves the cluster on GPLL0 at 800 MHz (divider 1).
 *
 * Above that, the vendor kernel (the WT88047's msm8916.dtsi clock-a53-8916,
 * clock-gcc-8916.c a53sspll, msm8916-regulator.dtsi apc_vreg_corner, its
 * cpr-regulator.c, mem-acc-regulator.c and spm.c) runs the cluster from the
 * A53 PLL at 0x0b016000, L x 19.2 MHz: 998.4, 1094.4, 1152 or 1209.6 MHz.
 * - The part's speed bin and PVS version cap it: QFPROM row 1 bits 34-36 and
 *   row 0 bits 55-56 (CPR's), and the clock driver's own reading of the
 *   corrected copies (0x5c004, 0x5c00c); the lower of their limits holds,
 *   1209.6 MHz at most, and a combination neither table lists stays at 800.
 * - Every one of those rates is CPR's TURBO fuse corner: the CPU rail (PM8916
 *   S2, a ULT buck: 375 mV + 12.5 mV a step) at the part's open-loop voltage,
 *   1.35 V plus the signed steps of 10 mV fused in row 27 bits 0-5 (the top
 *   bit the sign), rounded up to S2's steps, from 1.1625 to 1.35 V; the
 *   memory rail (MX) at SUPER_TURBO; the L1 memory accelerator (0x01946000,
 *   9 bits) at 0x101, or at NOMINAL's 0x100 where row 0 bit 52 is set.
 * - The rail moves as spm-regulator.c moves it: the L2's SAW2 state machine
 *   reset, the level written to its VCTL and PMIC data 3, its PMIC status
 *   awaited, then S2's setpoint read back here; going up, then the time its
 *   slew needs at qpnp_smps_init_step_rate's rate for a ULT buck (a 12.5 mV
 *   step every 20 << delay cycles of 19.2 MHz, delay from S2's STEP_CTRL,
 *   four fifths of that for margin). It never goes below what lk2nd left
 *   (TURBO's is then lk2nd's).
 * - The PLL starts as clock-pll.c's sr2 PLL does: L, M 0, N 1, its main
 *   output on (USER_CTL), bypass off, 10 us, reset off, its lock (STATUS bit
 *   16) awaited, output on.
 * Going up: the rail, the accelerator, then the PLL and the mux; across
 * rates the mux waits on GPLL0 while the PLL relocks; going down: the mux to
 * GPLL0, the PLL off, then the accelerator and the rail as lk2nd left them.
 * Only once Wi-Fi's start-up votes are in (the one RPM channel): MX at
 * SUPER_TURBO, and the PLL's supplies above 1 GHz, L7 at 1.8 V and CX at
 * NORMAL or above; their release keeps those (wcnss_power.c).
 * While pages work (include/cpu_load.h, as on the tablet and the Nexus 5) the
 * cluster rises at once to the highest rate the cap allows, and goes back to
 * 800 MHz a second after. The CPUs' temperature sets the
 * cap (mainline's msm8916.dtsi: TSENS sensors 5 and 4 for CPUs 0-1 and 2-3,
 * their passive trip at 75 C), calibrated as tsens-v0_1.c's calibrate_8916
 * does from QFPROM (0x5c0d0, 0x5c0ec): a rate every 250 ms down from 75 C,
 * to 800 MHz, and up again below 65 C; with no reading for a second (four
 * in a row), 800 MHz. Only TSENS's TM half (0x004a9000) is read, as the
 * vendor kernel reads it: its SROT half (0x004a8000), where mainline checks
 * that TSENS is on, belongs to TrustZone here, and reading it restarted the
 * phone (a PS_HOLD reset). A reading is each sensor's last code, read as
 * mainline's get_temp_common reads it (not waiting on TM's ready bit), and
 * counts only in range, which a TSENS left off (codes 0) never is. Standby
 * goes to 800 MHz and then 200 MHz. Anything that does not take leaves the
 * cluster at 800 MHz for the boot, the step down tried each turn until it
 * takes; until then chip sleep waits (redmi2_cpu_clock_boosted). */
static uint32_t read32(uintptr_t address) {
    uint32_t value = mmio_read32(address);
    barrier();
    return value;
}

static void write32(uintptr_t address, uint32_t value) {
    barrier();
    mmio_write32(address, value);
    barrier();
}

enum {
    CMD_RCGR = 0x0b011050,
    CFG_RCGR = 0x0b011054,
    UPDATE = 1,
    DIRTY_CFG = 1u << 4,
    SOURCE = 7u << 8,
    DIVIDER = 0x1f,
    FROM_GPLL0 = 4u << 8,
    FROM_PLL = 5u << 8,
    WHOLE = 1,
    QUARTER = 7,
    GPLL0_VOTE = 0x01845000,
    GPLL0_STATUS = 0x0182101c,
    GPLL0_ACTIVE = 1u << 17,
    UPDATE_US = 500,
    LOCK_US = 1000,
    PLL = 0x0b016000,
    PLL_MODE = 0x00,
    PLL_L = 0x04,
    PLL_M = 0x08,
    PLL_N = 0x0c,
    PLL_USER = 0x10,
    PLL_STATUS = 0x1c,
    PLL_LOCKED = 1u << 16,
    MODE_OUTPUT = 1,
    MODE_BYPASS_OFF = 2,
    MODE_RESET_OFF = 4,
    /* USER_CTL: the main output, and the VCO, MN counter, pre- and
     * post-dividers clock-pll.c sets (all zero here). */
    USER_MAIN = 1,
    USER_FIELDS = (3u << 28) | (1u << 24) | (1u << 12) | (3u << 8),
    L2_SAW = 0x0b012000,
    SAW_ID = 0x04,
    SAW_PMIC_STS = 0x14,
    SAW_RST = 0x18,
    SAW_VCTL = 0x1c,
    SAW_PMIC_DATA3 = 0x4c,
    SAW_ARBITER = 1u << 2,
    SAW_LEVEL = 0x700ff,
    S2 = 0x117, /* SID 1, peripheral 0x17 */
    S2_VSET = 0x41,
    S2_STEP_CTRL = 0x61,
    VSET_RANGE1 = 0x60, /* ULT_SMPS_RANGE_SPLIT: setpoints from here are range 1 */
    VSET_UV = 12500,
    ACC_SEL = 0x01946000,
    ACC_MASK = 0x1ff,
    ACC_NOMINAL = 0x100,
    ACC_TURBO = 0x101,
    QFPROM_RAW = 0x00058000,
    QFPROM = 0x0005c000,
    TSENS_TM = 0x004a9000,
    TSENS_STATUS = 0x30, /* + 4 a sensor */
    TICK_US = 250000,
    HOT_C = 75,
    COOL_C = 65,
    MISSES = 4, /* readings missed in a row before 800 MHz */
};

/* The points: the A53 PLL's L for 998.4, 1094.4, 1152 and 1209.6 MHz (L x
 * 19.2 MHz); point 0 is GPLL0's 800 MHz. */
static const uint8_t pll_l[] = {0, 52, 57, 60, 63};

/* Standby's: the configuration it saved, whether it runs at 200 MHz, and
 * when a wake-up whose restore did not take tries again (0: none). */
static uint32_t saved;
static bool slowed;
static uint64_t retry_at;

/* Above 800 MHz: started (the fuses, rail and sensors read), off for the
 * boot (failed, or nothing allowed), the highest point, the point now and
 * the temperature's cap; S2's setpoints, lk2nd's and TURBO's, and the wait
 * for its rise between them; the accelerator's, lk2nd's and TURBO's; the CPU
 * sensors' calibration (slope and offset, mainline's units); the next
 * temperature reading and the readings missed in a row; the load. */
static bool started, off;
static unsigned top, point, cap, missed;
static uint8_t boot_vset, turbo_vset;
static uint32_t rise_us;
static uint32_t boot_acc, turbo_acc;
static int32_t slope[2], offset[2];
static uint64_t next_tick;
static struct cpu_load load;

static bool wait_bits(uintptr_t address, uint32_t mask, uint32_t value, uint32_t limit) {
    uint64_t start = time_us();
    while ((read32(address) & mask) != value)
        if (time_us() - start >= limit) return false;
    return true;
}

static bool configure(uint32_t cfg) {
    write32(CFG_RCGR, cfg);
    write32(CMD_RCGR, read32(CMD_RCGR) | UPDATE);
    return wait_bits(CMD_RCGR, UPDATE, 0, UPDATE_US);
}

static bool mux(uint32_t source) {
    if (read32(CMD_RCGR) & (UPDATE | DIRTY_CFG)) return false;
    return configure((read32(CFG_RCGR) & ~(SOURCE | DIVIDER)) | source | WHOLE);
}

static void pll_stop(void) {
    write32(PLL + PLL_MODE, read32(PLL + PLL_MODE) & ~MODE_OUTPUT);
    write32(PLL + PLL_MODE, 0);
}

static bool pll_start(uint8_t l) {
    write32(PLL + PLL_MODE, 0);
    write32(PLL + PLL_L, l);
    write32(PLL + PLL_M, 0);
    write32(PLL + PLL_N, 1);
    write32(PLL + PLL_USER, (read32(PLL + PLL_USER) & ~USER_FIELDS) | USER_MAIN);
    write32(PLL + PLL_MODE, MODE_BYPASS_OFF);
    delay_us(10);
    write32(PLL + PLL_MODE, MODE_BYPASS_OFF | MODE_RESET_OFF);
    if (!wait_bits(PLL + PLL_STATUS, PLL_LOCKED, PLL_LOCKED, LOCK_US)) {
        write32(PLL + PLL_MODE, 0);
        return false;
    }
    write32(PLL + PLL_MODE, MODE_BYPASS_OFF | MODE_RESET_OFF | MODE_OUTPUT);
    return true;
}

static void accelerator(uint32_t value) { write32(ACC_SEL, (read32(ACC_SEL) & ~ACC_MASK) | value); }

/* The CPU rail at setpoint vset, through the L2's SAW, read back from S2. */
static bool rail(uint8_t vset) {
    if (!(read32(L2_SAW + SAW_ID) & SAW_ARBITER)) return false;
    write32(L2_SAW + SAW_RST, 1);
    write32(L2_SAW + SAW_VCTL, (read32(L2_SAW + SAW_VCTL) & ~SAW_LEVEL) | vset);
    write32(L2_SAW + SAW_PMIC_DATA3, (read32(L2_SAW + SAW_PMIC_DATA3) & ~SAW_LEVEL) | vset);
    uint8_t now = 0;
    return wait_bits(L2_SAW + SAW_PMIC_STS, 0xff, vset, 100) &&
           redmi2_power_hw_read(S2, S2_VSET, &now) && now == vset;
}

/* Back to 800 MHz on GPLL0, the PLL off, the accelerator and rail as lk2nd
 * left them. A mux change still pending may leave the CPUs on the PLL
 * whatever CFG_RCGR says: then nothing changes. */
static bool down(void) {
    if (!point) return true;
    if (read32(CMD_RCGR) & (UPDATE | DIRTY_CFG)) return false;
    if ((read32(CFG_RCGR) & SOURCE) == FROM_PLL && !mux(FROM_GPLL0)) return false;
    pll_stop();
    accelerator(boot_acc);
    if (!rail(boot_vset)) return false;
    point = 0;
    return true;
}

static bool go(unsigned to) {
    if (to == point) return true;
    if (!to) return down();
    if (!point) {
        if (!rail(turbo_vset)) {
            (void)rail(boot_vset);
            return false;
        }
        delay_us(rise_us);
        accelerator(turbo_acc);
    } else if (!mux(FROM_GPLL0)) return false;
    point = to; /* the rail and the accelerator are TURBO's from here */
    return pll_start(pll_l[to]) && mux(FROM_PLL);
}

/* The two CPU sensors' temperature, the hotter; false without a reading. */
static bool temperature(int *celsius) {
    static const unsigned sensors[2] = {4, 5};
    int hottest = -1000;
    for (unsigned i = 0; i < 2; ++i) {
        int32_t code = (int32_t)(read32(TSENS_TM + TSENS_STATUS + 4 * sensors[i]) & 0x3ff);
        int32_t num = code * 1000 - offset[i];
        int c = (num >= 0 ? num + slope[i] / 2 : num - slope[i] / 2) / slope[i];
        if (c < 0 || c > 125) return false;
        if (c > hottest) hottest = c;
    }
    *celsius = hottest;
    return true;
}

/* calibrate_8916: sensor slots 3 and 4 (hardware sensors 4 and 5). */
static bool sensors_calibrated(void) {
    uint32_t d0 = read32(QFPROM + 0xd0), d1 = read32(QFPROM + 0xd4),
             mode = read32(QFPROM + 0xec) >> 29;
    int32_t p1[2] = {500, 500}, p2[2] = {780, 780};
    if (mode == 2 || mode == 3) {
        int32_t base0 = (int32_t)(d0 & 0x7f);
        p1[0] = (base0 + (int32_t)((d1 & 0x3e0) >> 5)) << 3;
        p1[1] = (base0 + (int32_t)((d1 & 0xf8000) >> 15)) << 3;
    }
    if (mode == 3) {
        int32_t base1 = (int32_t)((d1 & 0xfe000000u) >> 25);
        p2[0] = (base1 + (int32_t)((d1 & 0x7c00) >> 10)) << 3;
        p2[1] = (base1 + (int32_t)((d1 & 0x1f00000) >> 20)) << 3;
    }
    for (unsigned i = 0; i < 2; ++i) {
        slope[i] = mode == 3 ? (p2[i] - p1[i]) * 1000 / 90 : 3200;
        if (slope[i] <= 0) return false;
        offset[i] = p1[i] * 1000 - 30 * slope[i];
    }
    int c;
    return temperature(&c);
}

/* The highest point the part's fuses allow, 0 for none. */
static unsigned allowed(void) {
    uint32_t row0 = read32(QFPROM_RAW + 4), row1 = read32(QFPROM_RAW + 12);
    unsigned bin = (row1 >> 2) & 7, pvs = (row0 >> 23) & 3, cpr = 0;
    /* cpr-speed-bin-max-corners: corners 8, 7, 9 and 5 are 1209.6, 1152,
     * 1363.2 and 998.4 MHz. */
    if (bin == 0) cpr = pvs == 0 ? 4 : pvs == 1 ? 3 : 0;
    else if (bin == 2 && pvs == 0) cpr = 4;
    else if (bin == 3 && pvs <= 1) cpr = 1;
    /* get_speed_bin_b, and the speedN-bin-vM tables. */
    uint32_t efuse1 = read32(QFPROM + 4);
    unsigned version = (efuse1 >> 18) & 3, clock_bin = version ? 0 : (efuse1 >> 23) & 3, clock = 0;
    if (!clock_bin) clock_bin = (read32(QFPROM + 12) >> 2) & 7;
    if (clock_bin == 0 && version <= 1) clock = 4;
    else if (clock_bin == 1 && version == 0) clock = 3;
    else if (clock_bin == 2 && version == 1) clock = 4;
    else if (clock_bin == 3 && version <= 1) clock = 1;
    return cpr < clock ? cpr : clock;
}

/* S2's slew in uV a microsecond, qpnp_smps_init_step_rate's for a ULT buck;
 * 0 without a reading. */
static uint32_t slew(void) {
    uint8_t ctrl;
    if (!redmi2_power_hw_read(S2, S2_STEP_CTRL, &ctrl)) return 0;
    uint32_t rate = 19200u * VSET_UV / (1000u * (20u << (ctrl & 7))) * 4 / 5;
    return rate ? rate : 1;
}

/* TURBO's open-loop setpoint on S2, 0 if out of range. */
static uint8_t turbo_setpoint(void) {
    uint32_t bits = read32(QFPROM_RAW + 27 * 8) & 0x3f;
    int32_t uv = 1350000 + ((bits & 0x20) ? -1 : 1) * (int32_t)(bits & 0x1f) * 10000;
    uv = (uv + VSET_UV - 1) / VSET_UV * VSET_UV;
    if (uv < 1162500) uv = 1162500;
    if (uv > 1350000) uv = 1350000;
    return (uint8_t)((uv - 375000) / VSET_UV);
}

static void start(void) {
    started = true;
    off = true;
    top = allowed();
    turbo_vset = turbo_setpoint();
    turbo_acc = (read32(QFPROM_RAW + 4) >> 20) & 1 ? ACC_NOMINAL : ACC_TURBO;
    boot_acc = read32(ACC_SEL) & ACC_MASK;
    uint32_t cfg = read32(CFG_RCGR), rate = slew();
    if (!top || !rate || !redmi2_power_hw_read(S2, S2_VSET, &boot_vset) ||
        boot_vset >= VSET_RANGE1 || (cfg & SOURCE) != FROM_GPLL0 || (cfg & DIVIDER) != WHOLE ||
        !(read32(L2_SAW + SAW_ID) & SAW_ARBITER) || !sensors_calibrated())
        return;
    if (turbo_vset < boot_vset) turbo_vset = boot_vset;
    rise_us = ((uint32_t)(turbo_vset - boot_vset) * VSET_UV + rate - 1) / rate;
    off = false;
    cap = top;
}

/* Back to the configuration standby saved. One the mux does not confirm
 * may still land: 200 MHz is queued behind it, as standby entry does, and
 * the polls try again a tick later, once the mux is idle. */
static void restore(void) {
    if (!configure(saved)) {
        (void)configure((saved & ~(SOURCE | DIVIDER)) | FROM_GPLL0 | QUARTER);
        retry_at = time_us() + TICK_US;
        return;
    }
    slowed = false;
    retry_at = next_tick = 0;
}

void redmi2_cpu_clock_poll(uint64_t user_us) {
    if (slowed) {
        if (retry_at && loop_time_us() >= retry_at && !(read32(CMD_RCGR) & (UPDATE | DIRTY_CFG)))
            restore();
        return;
    }
    if (started && off) {
        if (point) (void)down();
        return;
    }
    if (!started) {
        if (redmi2_wifi_clock_scaling()) start();
        return;
    }
    uint64_t now = loop_time_us();
    if (now >= next_tick) {
        next_tick = now + TICK_US;
        int celsius;
        if (!temperature(&celsius)) {
            if (++missed >= MISSES) cap = 0;
        } else {
            missed = 0;
            if (celsius >= HOT_C && cap) --cap;
            else if (celsius < COOL_C && cap < top) ++cap;
        }
    }
    bool busy;
    (void)cpu_load_window(&load, now, user_us, &busy);
    if (!go(cpu_load_working(&load, now) ? cap : 0)) {
        off = true;
        (void)down();
    }
}

bool redmi2_cpu_clock_boosted(void) { return point; }

uint32_t redmi2_cpu_clock_config(void) { return read32(CFG_RCGR); }

void redmi2_cpu_clock_reapply(uint32_t cfg) {
    if (read32(CFG_RCGR) != cfg) (void)configure(cfg);
}

void redmi2_cpu_clock_standby(bool slow) {
    if (slow) retry_at = 0;
    if (slow == slowed) return;
    if (!slow) {
        restore();
        return;
    }
    if (!down()) {
        off = true;
        return;
    }
    uint32_t cmd = read32(CMD_RCGR), cfg = read32(CFG_RCGR);
    if (cmd & (UPDATE | DIRTY_CFG)) return;
    uint32_t source = cfg & SOURCE;
    if (source != FROM_GPLL0 || (cfg & DIVIDER) >= QUARTER)
        return; /* Not GPLL0, or already at 200 MHz or below. */
    write32(GPLL0_VOTE, read32(GPLL0_VOTE) | 1);
    if (!wait_bits(GPLL0_STATUS, GPLL0_ACTIVE, GPLL0_ACTIVE, LOCK_US)) return;
    saved = cfg;
    if (!configure((cfg & ~(SOURCE | DIVIDER)) | FROM_GPLL0 | QUARTER)) {
        /* The change may still land: queue the old configuration behind it. */
        (void)configure(saved);
        return;
    }
    slowed = true;
}
