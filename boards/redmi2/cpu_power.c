#include "redmi2.h"
#include "arm/arm.h"
#include "smp.h"
#include "qcom/scm.h"
#include "qcom/io.h"

/* The other CPUs started, as the wt88047 vendor kernel starts them
 * (arch/arm/mach-msm/platsmp.c arm_release_secondary, msm8916_boot_secondary
 * and arm_smp_init_cpus; docs/redmi2.md); idle ones and then CPU 0
 * powered down; the whole chip asleep.
 *
 * Standalone power collapse of an MSM8916 core, as the vendor kernel
 * hotplugs one (msm-pm.c msm_pm_pc_hotplug) or idles one (msm_pm_collapse),
 * and mainline Linux v6.6 idles one on 32-bit MSM8916 (cpuidle-qcom-spm.c
 * qcom_cpu_spc with spm.c's 8916 data):
 * - each core's SAW2 v3.0 power controller (0x0b089000 + 0x10000 n; version
 *   at 0xfd0, major in bits 31:28, as the vendor's spm.c reads it; CFG 0x08,
 *   SPM_CTL 0x30, DLY 0x34, sequence at 0x400) gets spm.c's 8916 sequence,
 *   padded to 64 bytes, then CFG 1 and DLY 0x3c102800, then standby (start
 *   index 0) as its mode: sequence first, so a reset cannot start a partial one;
 * - to power down, the core selects the power-collapse sequence (index 5),
 *   takes the secure monitor's hand-off lock (TCSR mutex 7 at 0x0190c000,
 *   with 0x80 + its number), which the monitor releases, so that it sees the
 *   cores go down one at a time (lpm-levels.c lpm_cpu_pre_pc_cb takes it
 *   before every power collapse; one left held is released on the way back),
 *   cleans its L1 with caching on, as msm-pm.c flushes it before
 *   TERMINATE_PC (lines dirtied after that hold only dead stack), and calls
 *   SCM_CMD_TERMINATE_PC with L2 on (0): a secondary as
 *   SCM_CMD_CORE_HOTPLUGGED (0x10), restarting from scratch, CPU 0 as idle
 *   (mainline's QCOM_SCM_CPU_PWR_DOWN_L2_ON), resuming its saved context. If
 *   the firmware returns, an interrupt was pending: standby comes back; back
 *   from a power-down, standby comes back too, as qcom_cpu_spc restores it;
 * - SGI 0, the interrupt that releases a core at cold boot, powers a
 *   secondary up; the firmware then enters the warm-boot address. The core
 *   enables SGI 0 for itself before powering down, at Linux's default priority
 *   0xa0, as Linux's gic_cpu_config enables SGIs on every CPU (SOS2 otherwise
 *   leaves them alone), and disables it again once restarted, so a late
 *   wake-up SGI can neither disturb the restart nor reach a running core;
 * - CPU 0 wakes from frame 0 of the memory-mapped timer (0x0b020000 control,
 *   frame at 0x0b021000; physical SPI 8, virtual SPI 7, level, as the stock
 *   and mainline device trees list them), set up as Linux's arm_arch_timer.c
 *   chooses a frame: all of CNTACR's access bits tried, the virtual timer if
 *   CNTTIDR offers it and the bits stick, else the physical one. Its interrupt
 *   is enabled only while CPU 0 is down, so it never reaches the scheduler.
 *   Boot checks live that it reaches CPU 0's interface, as the scheduler
 *   timer's route is checked: otherwise a powered-down CPU 0 would never wake.
 *   A clock that jumps across a power-down stops further ones. CPU 0's
 *   banked GIC state (CPU interface control, priority mask and binary point;
 *   SGI/PPI enables, priorities and PPI configuration) is saved before and
 *   written back after, as Linux's gic_cpu_save/gic_cpu_restore and
 *   gic_cpu_if_up do around a CPU power-down. One more level-triggered SPI
 *   (the PMIC arbiter's, for the power key) can wake it too: routed to CPU 0
 *   the same way, enabled only while CPU 0 is down and only if its line is
 *   low as CPU 0 goes down, so a stuck line cannot keep CPU 0 up;
 * - ACC + 8 bit 18 reports a core collapsed (the vendor's
 *   qcom,cpu-sleep-status, read by msm_pm_wait_cpu_shutdown).
 * The L2 cache can go off with CPU 0, as the vendor's lpm-levels.c takes
 * the cluster down when its last CPU suspends (level l2-pc of
 * msm8916-pm.dtsi):
 * - boot programs the L2's SAW2 v3.0 (0x0b012000) as spm.c programs it from
 *   that device tree: CFG 0x1f, the AVS registers cleared, SPM_CTL 0x0e
 *   (disabled), SPM_DLY 0x3c102800, PMIC data 0, 1, 4 and 5 (the APC rail's
 *   commands), and its retention, GDHS and power-collapse sequences packed
 *   from 0x400 (starting at 0, 4 and 28), the rest of the entries zero; it
 *   routes the RPM's wake interrupt to CPU 0 (SPI 171, rising edge,
 *   mpm-of.c), enabled only during such a power-down;
 * - with the three secondaries down, the L2's SAW is enabled with power
 *   collapse (the L2 and the APC rail off) and the PC mode bit, CPU 0's SAW
 *   gets the vendor's collapse value (0x0001005f), and the collapse cleans
 *   every cache level (msm_pm_collapse's flush_cache_all) and calls
 *   TERMINATE_PC with L2 off (1). The sequence hands the chip to the RPM,
 *   which applies the sleep set and wakes it through the MPM;
 * - back, CPU 0's SAW gets its value from before and the L2's SAW is
 *   disabled again.
 *
 * Whole-chip sleep, as the vendor kernel suspends an MSM8916 (lpm-levels.c
 * lpm_suspend_enter at cluster level l2-pc, msm8916-pm.dtsi): in standby's
 * quiet polls, with the three secondaries powered down, the display off and
 * the RPM's clock scaling on (Wi-Fi's start-up), the L2 cache goes off with
 * CPU 0 and its sequence hands the chip to the RPM.
 * The RPM applies the sleep set (Wi-Fi's, rpm.c, releasing the crystal and
 * core rails Wi-Fi's start-up voted for) and, as every master allows, turns
 * the crystal off (XO shutdown) and lowers the core rails as well (VDD
 * minimum), then wakes the chip through the MPM:
 * - the vMPM in RPM message RAM (0x601d0, mpm-of.c msm_mpm_set): the wake
 *   time as an absolute count of the 19.2 MHz counter, pin 62 enabled and
 *   level high (the SPMI arbiter's interrupt for this processor: the power
 *   key), no edges, status cleared; then APCS IPC bit 1 (0x0b011008).
 * Across each sleep the 19.2 MHz counter is checked against the MPM's 32 kHz
 * sleep counter (0x004a3000): if it lagged, the crystal stopped it, and
 * whole-chip sleep stops for the boot. The CPU clock's mux is checked too
 * (ramp_up_first_cpu). Ten sleeps in a row that the firmware refuses stop it
 * for that standby. An RPM request never answered keeps the chip awake (the
 * vendor never sleeps with one outstanding). */
enum {
    SAW = 0x0b089000,
    SAW_STRIDE = 0x10000,
    SAW_CFG = 0x08,
    SAW_CTL = 0x30,
    SAW_DLY = 0x34,
    SAW_SEQ = 0x400,
    SAW_VERSION = 0xfd0,
    CTL_EN = 1,
    CTL_INDEX_SHIFT = 4,
    CTL_INDEX = 0x7fu << 4,
    STANDBY = 0,
    COLLAPSE = 5,
    SEQ_WORDS = 16,
    ACC = 0x0b088000, /* and its strides, like the SAWs' */
    ACC_CONTROL = 0x04,
    ACC_SWITCH = 0x14,
    CPU_COUNT = 0x0b011030, /* bits 3:0 */
    ACC_SLEEP_STATUS = 0x08,
    COLLAPSED = 1u << 18,
    GICD = 0x0b000000,
    GICD_ISENABLER = 0x100,
    GICD_ICENABLER = 0x180,
    GICD_ISPENDR = 0x200,
    GICD_ICPENDR = 0x280,
    GICD_IPRIORITYR = 0x400,
    GICD_ITARGETSR = 0x800,
    GICD_ICFGR = 0xc00,
    GICD_SGIR = 0xf00,
    GICD_CPENDSGIR = 0xf10,
    GICC_HPPIR = 0x0b002018,
    SPURIOUS = 1023,
    PROBE_US = 1000,
    PROBE_LIMIT_US = 20000,
    JUMP_US = 1000000,
    GICC_CTLR = 0x0b002000,
    GICC_PMR = 0x0b002004,
    GICC_BPR = 0x0b002008,
    PRIVATE_PRIORITIES = 8,
    SGI0 = 0,
    PRIORITY = 0xa0,
    TIMER_CONTROL = 0x0b020000,
    CNTTIDR = 0x08,
    CNTACR0 = 0x40,
    FRAME = 0x0b021000,
    CNTPCT = 0x00,
    CNTVCT = 0x08,
    CNTFRQ = 0x10,
    CNTP_CVAL = 0x20,
    CNTP_CTL = 0x2c,
    CNTV_CVAL = 0x30,
    CNTV_CTL = 0x3c,
    RPCT = 1,
    RVCT = 2,
    RFRQ = 4,
    RVOFF = 8,
    RWVT = 16,
    RWPT = 32,
    FRAME0_VIRTUAL = 2,
    TIMER_ENABLE = 1,
    PHYSICAL_SPI = 32 + 8,
    VIRTUAL_SPI = 32 + 7,
    HOTPLUGGED = 0x10,
    L2_ON = 0,
    L2_SAW = 0x0b012000,
    SAW_ID = 0x04,
    SAW_AVS = 0x20,
    SAW_PMIC_DATA = 0x40,
    L2_CFG = 0x1f,
    CTL_VENDOR = 0x0e,
    PC_MODE = 1u << 16,
    L2_PC = 28,
    L2_OFF_FLAG = 1,
    CPU_COLLAPSE = PC_MODE | CTL_VENDOR | (COLLAPSE << 4) | CTL_EN,
    L2_COLLAPSE = PC_MODE | CTL_VENDOR | (L2_PC << 4),
    MPM_WAKE = 32 + 171,
    HANDOFF = 0x0190c000,
    HANDOFF_TOKEN = 0x80,
    HANDOFF_US = 10000,
    VMPM = 0x000601d0, /* its wake time, then pins' enable, edges, level and status, 64 bits each */
    KEY_PIN = 1u << 30,
    IPC = 0x0b011008,
    IPC_MPM = 2,
    SLEEP_COUNTER = 0x004a3000,
    SLEEP_HZ = 32768,
    COUNTER_HZ = 19200000,
    FALL_LIMIT = 10,
};

static const unsigned char sequence[] = {0x60, 0x03, 0x60, 0x0b, 0x0f, 0x20, 0x10, 0x80, 0x30,
                                         0x90, 0x5b, 0x60, 0x03, 0x60, 0x3b, 0x76, 0x76, 0x0b,
                                         0x94, 0x5b, 0x80, 0x10, 0x26, 0x30, 0x0f};
/* The L2's sequences, packed as spm.c packs them: retention (0), GDHS (4),
 * power collapse (28), each ending with 0x0f. */
static const unsigned char l2_sequence[] = {
    0x00,0x03,0x00,0x0f,
    0x00,0x20,0x32,0x6b,0xc0,0xe0,0xd0,0x42,0xf0,0x03,0x50,0x4e,0x02,0x02,0xd0,0xe0,
    0xc0,0x22,0x6b,0x02,0x32,0x52,0xf0,0x0f,
    0x00,0x32,0xb0,0x10,0xe0,0xd0,0x6b,0xc0,0x42,0x51,0x11,0x07,0x01,0x41,0xb0,0x50,
    0x4e,0x02,0x02,0xc0,0xd0,0x12,0xe0,0x6b,0x02,0x32,0x50,0x0f
};
static const uint32_t l2_pmic_data[8] = {0x05030080, 0x00030000, 0, 0,
                                         0x00010080, 0x00010000, 0, 0};
static unsigned cores, released, warm; /* warm: whose warm-boot entry the firmware accepted */
static unsigned ready;                 /* the CPUs that can power down */
/* CPU 0's wake-up: timer frame registers, interrupt and counter frequency. */
static uintptr_t count_reg, cval_reg, ctl_reg;
static unsigned wake_irq;
static uint32_t frequency, timer_access;
static bool cpu0_ready;
/* The extra wake-up interrupt, whether its line was up around the last
 * power-down, and whether it rose during it. */
static unsigned source_irq;
static bool source_seen, source_rose;
/* Whole-chip sleep: the L2's controller set up, no more of it this boot,
 * standby asked for it; the sleeps the firmware refused in a row. */
static bool l2_ready, stopped, active;
static unsigned consecutive;

unsigned redmi2_smp_prepare(uint32_t boot_mpidr) {
    if (boot_mpidr) return 1;
    unsigned count = read32(CPU_COUNT) & 15, all = (1u << count) - 1, secondary = all & ~1u;
    if (count < 2 || count > 4 || !qcom_scm_cpu_boot((uintptr_t)arm_secondary_entry, all, false))
        return 1;
    /* After a power-down the firmware enters the shared warm entry (CPU 0
     * resumes, the others restart). Register it now, before the PAS setup
     * reinitializes the transport; without CPU 0, for the others only. */
    uintptr_t entry = (uintptr_t)arm_warm_entry;
    warm = qcom_scm_cpu_boot(entry, all, true)         ? all
           : qcom_scm_cpu_boot(entry, secondary, true) ? secondary
                                                       : 0;
    cores = count;
    return count;
}

/* time_us truncates counter fractions: three reported microseconds are at
 * least the stock driver's two. */
bool redmi2_smp_release(unsigned cpu) {
    enum { STEP_US = 3 };
    if (!cpu || cpu >= cores || (released & (1u << cpu))) return false;
    released |= 1u << cpu; /* Never replay a partial power sequence. */
    uintptr_t acc = ACC + cpu * SAW_STRIDE;
    delay_us(STEP_US);
    write32(acc + ACC_CONTROL, 0x33);
    write32(acc + ACC_SWITCH, 0x10000001);
    delay_us(STEP_US);
    write32(acc + ACC_CONTROL, 0x31);
    write32(acc + ACC_CONTROL, 0x39);
    delay_us(STEP_US);
    write32(acc + ACC_CONTROL, 0x20038);
    delay_us(STEP_US);
    write32(acc + ACC_CONTROL, 0x20008);
    write32(acc + ACC_CONTROL, 0x20088);
    write32(GICD + GICD_SGIR, (1u << cpu) << 16); /* SGI 0 to that CPU */
    return true;
}

/* spm.c spm_register_write_sync, bounded. */
static bool sync_write(uintptr_t reg, uint32_t value) {
    for (unsigned i = 0; i < 1000; ++i) {
        write32(reg, value);
        if (read32(reg) == value) return true;
    }
    return false;
}

/* spm.c spm_set_low_power_mode. */
static bool mode(unsigned cpu, unsigned index) {
    uintptr_t ctl = SAW + cpu * SAW_STRIDE + SAW_CTL;
    return sync_write(ctl, (read32(ctl) & ~CTL_INDEX) | index << CTL_INDEX_SHIFT | CTL_EN);
}

/* A controller's sequences, packed as spm.c packs them, zeros to its end. */
static void write_sequence(uintptr_t saw, const unsigned char *bytes, size_t size, unsigned words) {
    for (unsigned i = 0; i < words; ++i) {
        uint32_t word = 0;
        for (unsigned b = 0; b < 4 && 4 * i + b < size; ++b)
            word |= (uint32_t)bytes[4 * i + b] << (8 * b);
        write32(saw + SAW_SEQ + 4 * i, word);
    }
}

/* GICv2 byte-per-interrupt fields, through their 32-bit words. */
static void irq_byte(uintptr_t reg, unsigned irq, uint32_t value) {
    uintptr_t word = GICD + reg + (irq & ~3u);
    unsigned shift = 8 * (irq & 3);
    update32(word, 0xffu << shift, value << shift);
}

static void irq_bit(uintptr_t reg, unsigned irq) {
    write32(GICD + reg + 4 * (irq / 32), 1u << (irq % 32));
}

/* Level-triggered or on its rising edge, to CPU 0, at Linux's default
 * priority. */
static void route_to_cpu0(unsigned irq, bool edge) {
    uint32_t bit = 2u << (2 * (irq % 16));
    update32(GICD + GICD_ICFGR + 4 * (irq / 16), bit, edge ? bit : 0);
    irq_byte(GICD_IPRIORITYR, irq, PRIORITY);
    irq_byte(GICD_ITARGETSR, irq, 1);
}

/* A level interrupt is pending while its line is up, enabled or not. */
static bool raised(unsigned irq) {
    return read32(GICD + GICD_ISPENDR + 4 * (irq / 32)) & (1u << (irq % 32));
}

/* A counter another clock moves: its two halves read until they agree. */
static uint64_t count_at(uintptr_t reg) {
    uint32_t high, low, again;
    do {
        high = read32(reg + 4);
        low = read32(reg);
        again = read32(reg + 4);
    } while (high != again);
    return (uint64_t)high << 32 | low;
}

static void wake_irq_off(void) {
    write32(ctl_reg, 0); /* The level interrupt drops with the timer. */
    irq_bit(GICD_ICENABLER, wake_irq);
    irq_bit(GICD_ICPENDR, wake_irq);
}

static void wake_in(uint32_t microseconds) {
    uint64_t when = count_at(count_reg) + (uint64_t)microseconds * frequency / 1000000u;
    write32(cval_reg, (uint32_t)when);
    write32(cval_reg + 4, (uint32_t)(when >> 32));
    irq_bit(GICD_ICPENDR, wake_irq);
    write32(ctl_reg, TIMER_ENABLE);
    irq_bit(GICD_ISENABLER, wake_irq);
}

/* With CPU 0's interrupts masked: the timer fires in 1 ms; its interrupt must
 * become CPU 0's highest pending one within 20 ms. */
static bool wake_probe(void) {
    uint64_t start = time_us();
    bool seen = false;
    wake_in(PROBE_US);
    while (!seen && time_us() - start < PROBE_LIMIT_US)
        seen = (read32(GICC_HPPIR) & SPURIOUS) == wake_irq;
    wake_irq_off();
    return seen && (read32(GICC_HPPIR) & SPURIOUS) == SPURIOUS;
}

static void cpu0_init(void) {
    uint32_t features = read32(TIMER_CONTROL + CNTTIDR);
    write32(TIMER_CONTROL + CNTACR0, RPCT | RVCT | RFRQ | RVOFF | RWVT | RWPT);
    uint32_t access = timer_access = read32(TIMER_CONTROL + CNTACR0);
    if ((features & FRAME0_VIRTUAL) && (access & (RWVT | RVCT)) == (RWVT | RVCT)) {
        count_reg = FRAME + CNTVCT;
        cval_reg = FRAME + CNTV_CVAL;
        ctl_reg = FRAME + CNTV_CTL;
        wake_irq = VIRTUAL_SPI;
    } else if ((access & (RWPT | RPCT)) == (RWPT | RPCT)) {
        count_reg = FRAME + CNTPCT;
        cval_reg = FRAME + CNTP_CVAL;
        ctl_reg = FRAME + CNTP_CTL;
        wake_irq = PHYSICAL_SPI;
    } else return;
    frequency = (access & RFRQ) ? read32(FRAME + CNTFRQ) : 0;
    if (!frequency || frequency > 100000000) frequency = 19200000;
    wake_irq_off();
    route_to_cpu0(wake_irq, false);
    cpu0_ready = wake_probe();
}

unsigned redmi2_cpu_power_init(unsigned mask) {
    mask &= warm;
    for (unsigned cpu = 0; cpu < 4; ++cpu) {
        uintptr_t saw = SAW + cpu * SAW_STRIDE;
        if (!(mask & (1u << cpu)) || (read32(saw + SAW_VERSION) >> 28) != 3) continue;
        write_sequence(saw, sequence, sizeof(sequence), SEQ_WORDS);
        write32(saw + SAW_CFG, 1);
        write32(saw + SAW_DLY, 0x3c102800);
        if (mode(cpu, STANDBY)) ready |= 1u << cpu;
    }
    if (ready & 1) cpu0_init();
    return ready & ~1u;
}

/* On the CPU itself, with the collapse sequence selected: the hand-off lock,
 * the caches (every level with the L2 going off), then the call, which never
 * returns if the firmware powers the CPU down. */
static void collapse(unsigned cpu, uint32_t flags) {
    uint32_t token = HANDOFF_TOKEN + cpu;
    uint64_t start = time_us();
    do write32(HANDOFF, token);
    while (read32(HANDOFF) != token && time_us() - start < HANDOFF_US);
    if (read32(HANDOFF) != token) return;
    if (flags & L2_OFF_FLAG) arm_dcache_clean_invalidate_all();
    else arm_dcache_clean_invalidate_local();
    qcom_scm_cpu_power_down(cpu, flags);
}

void redmi2_cpu_power_off(unsigned cpu) {
    if (!(ready & (1u << cpu))) return;
    /* A stale wake-up SGI would abort the collapse at once; then the next
     * one must reach this CPU. These GIC registers are banked per CPU. */
    write32(GICD + GICD_CPENDSGIR, 0xff);
    irq_byte(GICD_IPRIORITYR, SGI0, PRIORITY);
    irq_bit(GICD_ISENABLER, SGI0);
    if (mode(cpu, COLLAPSE)) collapse(cpu, HOTPLUGGED | L2_ON);
    redmi2_cpu_power_resumed(cpu);
}

void redmi2_cpu_power_resumed(unsigned cpu) {
    if (ready & (1u << cpu)) (void)mode(cpu, STANDBY);
    if (read32(HANDOFF) == HANDOFF_TOKEN + cpu)
        write32(HANDOFF, 0); /* Left held by the monitor. */
    irq_bit(GICD_ICENABLER, SGI0);
    write32(GICD + GICD_CPENDSGIR, 0xff);
}

void redmi2_cpu_power_wake(unsigned mask) {
    mask &= ready & 0xeu;
    if (mask) write32(GICD + GICD_SGIR, mask << 16); /* SGI 0, target list. */
}

static void cpu0_down(void) {
    if (mode(0, COLLAPSE)) collapse(0, L2_ON);
}

static struct {
    uint32_t ctlr, pmr, bpr, enabled, config, priority[PRIVATE_PRIORITIES];
} gic;

static void gic_save(void) {
    gic.ctlr = read32(GICC_CTLR);
    gic.pmr = read32(GICC_PMR);
    gic.bpr = read32(GICC_BPR);
    gic.enabled = read32(GICD + GICD_ISENABLER);
    gic.config = read32(GICD + GICD_ICFGR + 4);
    for (unsigned i = 0; i < PRIVATE_PRIORITIES; ++i)
        gic.priority[i] = read32(GICD + GICD_IPRIORITYR + 4 * i);
}

static void gic_restore(void) {
    for (unsigned i = 0; i < PRIVATE_PRIORITIES; ++i)
        write32(GICD + GICD_IPRIORITYR + 4 * i, gic.priority[i]);
    write32(GICD + GICD_ICFGR + 4, gic.config);
    write32(GICD + GICD_ICENABLER, ~gic.enabled);
    write32(GICD + GICD_ISENABLER, gic.enabled);
    write32(GICC_PMR, gic.pmr);
    write32(GICC_BPR, gic.bpr);
    write32(GICC_CTLR, gic.ctlr);
}

void redmi2_cpu0_wake_source(unsigned irq) {
    if (source_irq) irq_bit(GICD_ICENABLER, source_irq);
    source_irq = 0;
    if (!cpu0_ready || irq < 32 || irq >= 1020) return;
    irq_bit(GICD_ICENABLER, irq);
    route_to_cpu0(irq, false);
    source_irq = irq;
}

bool redmi2_cpu0_source_raised(void) { return source_irq && raised(source_irq); }

bool redmi2_cpu0_source_seen(void) { return source_seen; }

/* CPU 0 powered down by down until the time or the extra line wakes it: true
 * once it is back, false if the firmware kept it on. */
static bool suspend(void (*down)(void), uint32_t microseconds) {
    source_seen = source_irq && raised(source_irq);
    bool source = source_irq && !source_seen;
    if (source) irq_bit(GICD_ISENABLER, source_irq);
    gic_save();
    wake_in(microseconds);
    bool resumed = !arm_cpu0_suspend(down);
    if (resumed) gic_restore();
    wake_irq_off();
    if (source) {
        source_seen = raised(source_irq);
        irq_bit(GICD_ICENABLER, source_irq);
    }
    source_rose = source && source_seen;
    return resumed;
}

/* Back from a power-down begun at start: the VFP on again, which the
 * power-up cleared; and none any more if the clock jumped across it. */
static void resumed(uint64_t start, uint32_t microseconds) {
    user_runtime_init();
    uint64_t now = time_us();
    if (now < start || now - start > (uint64_t)microseconds + JUMP_US) cpu0_ready = false;
}

bool redmi2_cpu0_sleep(uint32_t microseconds) {
    if (!cpu0_ready) return false;
    uint64_t start = time_us();
    bool slept = suspend(cpu0_down, microseconds);
    redmi2_cpu_power_resumed(0);
    if (slept) resumed(start, microseconds);
    /* Kept up by the extra line: return at once, so the caller polls now. */
    return slept || source_rose;
}

/* The 19.2 MHz count the MPM's timer goes by, 0 once CPU 0 stays up. */
static uint64_t chip_count(void) { return cpu0_ready ? count_at(FRAME + CNTPCT) : 0; }

void redmi2_chip_sleep_init(void) {
    if (!cpu0_ready || !(timer_access & RPCT)) return;
    if ((read32(L2_SAW + SAW_VERSION) >> 28) != 3) return;
    unsigned entries = read32(L2_SAW + SAW_ID) >> 24;
    if (entries < (sizeof(l2_sequence) + 3) / 4 || entries > 64) return;
    write32(L2_SAW + SAW_CFG, L2_CFG);
    for (unsigned i = 0; i < 4; ++i) write32(L2_SAW + SAW_AVS + 4 * i, 0);
    if (!sync_write(L2_SAW + SAW_CTL, CTL_VENDOR)) return;
    write32(L2_SAW + SAW_DLY, 0x3c102800);
    for (unsigned i = 0; i < 8; ++i) write32(L2_SAW + SAW_PMIC_DATA + 4 * i, l2_pmic_data[i]);
    write_sequence(L2_SAW, l2_sequence, sizeof(l2_sequence), entries);
    /* The RPM's wake interrupt. */
    irq_bit(GICD_ICENABLER, MPM_WAKE);
    route_to_cpu0(MPM_WAKE, true);
    irq_bit(GICD_ICPENDR, MPM_WAKE);
    l2_ready = true;
}

/* A register written by another processor, read until two reads agree. */
static uint32_t settled(uintptr_t address) {
    uint32_t value = read32(address);
    for (unsigned i = 0; i < 4; ++i) {
        uint32_t again = read32(address);
        if (again == value) break;
        value = again;
    }
    return value;
}

/* As msm_pm_collapse with the L2 going off. */
static void cpu0_down_deep(void) {
    if (sync_write(SAW + SAW_CTL, CPU_COLLAPSE)) collapse(0, L2_OFF_FLAG);
}

void redmi2_chip_sleep_standby(bool on) {
    consecutive = 0;
    active = on && l2_ready && !stopped;
    if (active) redmi2_wifi_sleep_set();
}

bool redmi2_chip_sleep(uint32_t microseconds) {
    /* A display left running would lose its PHY's settings under it, and
     * without the RPM's clock scaling RAM would come back slow. */
    if (!active || stopped || consecutive >= FALL_LIMIT || !redmi2_display_off() ||
        !redmi2_wifi_chip_may_sleep() || redmi2_cpu_clock_boosted())
        return false;
    for (unsigned cpu = 1; cpu < 4; ++cpu)
        if (!(ready & (1u << cpu)) ||
            !(read32(ACC + cpu * SAW_STRIDE + ACC_SLEEP_STATUS) & COLLAPSED))
            return false;
    uint64_t start = chip_count();
    if (!start) return false;
    uint32_t clock = redmi2_cpu_clock_config(), sleep_start = settled(SLEEP_COUNTER);
    /* The MPM's wake-up for the RPM (msm_mpm_set), then its doorbell. */
    uint64_t wake = start + (uint64_t)microseconds * (COUNTER_HZ / 1000) / 1000;
    const uint32_t vmpm[12] = {(uint32_t)wake, (uint32_t)(wake >> 32), 0, KEY_PIN, 0, 0, 0, 0,
                               0, KEY_PIN, 0, 0};
    for (unsigned i = 0; i < 12; ++i) write32(VMPM + 4 * i, vmpm[i]);
    write32(IPC, IPC_MPM);
    uint64_t began = time_us();
    uint32_t cpu_ctl = read32(SAW + SAW_CTL);
    if (!sync_write(L2_SAW + SAW_CTL, L2_COLLAPSE | CTL_EN)) {
        (void)sync_write(L2_SAW + SAW_CTL, CTL_VENDOR);
        stopped = true;
        return false;
    }
    irq_bit(GICD_ICPENDR, MPM_WAKE);
    irq_bit(GICD_ISENABLER, MPM_WAKE);
    bool slept = suspend(cpu0_down_deep, microseconds);
    (void)sync_write(SAW + SAW_CTL, cpu_ctl);
    irq_bit(GICD_ICENABLER, MPM_WAKE);
    irq_bit(GICD_ICPENDR, MPM_WAKE);
    (void)sync_write(L2_SAW + SAW_CTL,
                     L2_COLLAPSE); /* Disabled, the rest kept (the vendor's shadow). */
    redmi2_cpu_power_resumed(0);
    if (!slept) {
        /* The key's line came up as CPU 0 went down: the caller polls it now. */
        if (source_seen) return true;
        ++consecutive;
        return false;
    }
    resumed(began, microseconds);
    consecutive = 0;
    uint64_t counted = chip_count() - start,
             expected = (uint64_t)(settled(SLEEP_COUNTER) - sleep_start) * COUNTER_HZ / SLEEP_HZ;
    if (counted + counted / 1000 + 2 * COUNTER_HZ / SLEEP_HZ < expected) stopped = true;
    redmi2_cpu_clock_reapply(clock);
    return true;
}

unsigned redmi2_cpu0_wake_irq(void) { return cpu0_ready ? wake_irq : 0; }
