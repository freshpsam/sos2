#include "pc.h"
#include "machine.h"
#include "platform.h"

/* The chipset's TCO watchdog, started at the handoff and fed from CPU 0's
 * loop at most once a second, as the tablet's is (boards/gta7lite): two
 * stages of STAGE_S, so a PC whose loop stops restarts about 2 minutes
 * later, and a trial that hangs returns to the installed system as one at
 * its deadline does (kernel/protection/system_update.c). The timer counts
 * down in 0.6 s ticks; its first expiry sets TIMEOUT (and asks the
 * firmware's SMI handler, with TCO_EN), its second restarts the PC unless
 * the chipset's no-reboot bit is set; writing TCO_RLD starts the count
 * again. Two chipsets: ICH9, QEMU's q35 (TCO at PMBASE + 60h, the
 * no-reboot bit in the RCBA's GCS), and Intel's 100- and 200-series PCHs,
 * the OptiPlex 7050's (TCO at the SMBus function's TCOBASE, the no-reboot
 * bit in the SMBus controller's sideband register, behind the hidden
 * P2SB's window).
 * Intel I/O Controller Hub 9 datasheet (316972: 13.9, TCO I/O; 10.1.75,
 * GCS); Intel 200 Series PCH datasheet volume 2 (335193: SMBus TCOBASE and
 * TCOCTL, P2SB SBREG_BAR and P2SBC); Linux's iTCO_wdt, i2c-i801 and p2sb
 * for the sideband address of the no-reboot bit. */
enum {
    TCO_RLD = 0x00,
    TCO1_STS = 0x04,
    TCO2_STS = 0x06,
    TCO1_CNT = 0x08,
    TCO_TMR = 0x12,
    TIMEOUT = 1 << 3,      /* TCO1_STS: the first expiry */
    SECOND_TO = 1 << 1,    /* TCO2_STS: the second, which restarted the PC */
    TMR_HLT = 1 << 11,     /* TCO1_CNT: the timer halted */
    TCO_LOCK = 1 << 12,    /* TCO1_CNT: TCO_EN locked */
    SMI_EN = 0x30,         /* from the ACPI base */
    TCO_EN = 1 << 13,      /* SMI_EN: the first expiry goes to the firmware */
    TICKS_MAX = 0x3ff,
    STAGE_S = 60,
    FEED_US = 1000000,
};

static uint16_t base, smi_enable; /* ports: TCO's first, SMI_EN, or 0 */
static uintptr_t no_reboot;       /* the register with the no-reboot bit, mapped, or 0 */
static uint32_t no_reboot_bit;
static bool running;
static uint64_t fed_at;

static uint16_t tco_in(unsigned reg) { return x86_inw((uint16_t)(base + reg)); }
static void tco_out(unsigned reg, uint16_t value) { x86_outw((uint16_t)(base + reg), value); }

/* ICH9: PMBASE and ACPI_EN in the LPC function, RCBA's 16 KiB with GCS at
 * 3410h, NO_REBOOT bit 5. */
static void ich9(struct platform_devices *d, const struct pci_function *lpc) {
    uint32_t pmbase = pci_read32(lpc, 0x40) & 0xff80;
    if (!pmbase || !(pci_read32(lpc, 0x44) & 0x80)) return;
    base = (uint16_t)(pmbase + 0x60);
    smi_enable = (uint16_t)(pmbase + SMI_EN);
    uint32_t rcba = pci_read32(lpc, 0xf0);
    if (!(rcba & 1)) return;
    uintptr_t page = pci_map_window(d, (rcba & ~0x3fffu) + 0x3000, 4096);
    if (page) {
        no_reboot = page + 0x410;
        no_reboot_bit = 1 << 5;
    }
}

/* A 100- or 200-series PCH: TCOBASE and TCOCTL's TCO_BASE_EN in the SMBus
 * function; the P2SB (00:1f.1) shown for as long as reading its SBREG_BAR
 * takes, as the firmware hides it; the SMBus controller's general control
 * at port C6h, offset Ch, NR bit 1. */
static void pch(struct platform_devices *d, const struct pci_function *smbus) {
    uint32_t tcobase = pci_read32(smbus, 0x50) & 0xffe0;
    if (!tcobase || !(pci_read32(smbus, 0x54) & 0x100)) return;
    base = (uint16_t)tcobase;
    if (d->pm1a_event) smi_enable = (uint16_t)(d->pm1a_event + SMI_EN);
    const struct pci_function p2sb = {.bus = 0, .device = 0x1f, .function = 1};
    bool hidden = pci_read32(&p2sb, 0xe0) & 0x100;
    if (hidden) pci_write32(&p2sb, 0xe0, 0);
    uint32_t id = pci_read32(&p2sb, 0);
    uint64_t sbreg = (pci_read32(&p2sb, 0x10) & ~0xfu) | (uint64_t)pci_read32(&p2sb, 0x14) << 32;
    if (hidden) pci_write32(&p2sb, 0xe0, 0x100);
    if ((id & 0xffff) != 0x8086 || !sbreg || (sbreg & 0xffffff)) {
        pc_log("watchdog: P2SB %08x, SBREG_BAR %llx: no sideband window", id,
               (unsigned long long)sbreg);
        return;
    }
    uintptr_t page = pci_map_window(d, sbreg + (0xc6u << 16), 4096);
    if (page) {
        no_reboot = page + 0xc;
        no_reboot_bit = 1 << 1;
    }
}

static void start(void) {
    const unsigned ticks = STAGE_S * 10 / 6;
    const char *reboot = "unknown";
    if (no_reboot) {
        uint32_t value = mmio_read32(no_reboot);
        if (value & no_reboot_bit) mmio_write32(no_reboot, value & ~no_reboot_bit);
        reboot = mmio_read32(no_reboot) & no_reboot_bit ? "stuck on" : "off";
    }
    /* The first expiry to the timer alone: firmware that answers it can
     * reload the timer, and then the second never comes. */
    uint16_t control = tco_in(TCO1_CNT);
    uint32_t smi = smi_enable ? x86_inl(smi_enable) : 0;
    if ((smi & TCO_EN) && !(control & TCO_LOCK)) {
        x86_outl(smi_enable, smi & ~(uint32_t)TCO_EN);
        smi = x86_inl(smi_enable);
    }
    uint16_t timer = tco_in(TCO_TMR);
    tco_out(TCO_TMR, (uint16_t)((timer & ~TICKS_MAX) | ticks));
    tco_out(TCO1_STS, TIMEOUT);
    tco_out(TCO_RLD, 1);
    tco_out(TCO1_CNT, control & ~TMR_HLT);
    control = tco_in(TCO1_CNT);
    running = !(control & TMR_HLT) && (tco_in(TCO_TMR) & TICKS_MAX) == ticks;
    fed_at = time_us();
    pc_log("watchdog: %s, %u s a stage; no-reboot %s, TCO SMIs %s (TCO1_CNT %04x, SMI_EN %08x)",
           running ? "running" : "did not start", STAGE_S, reboot, smi & TCO_EN ? "on" : "off",
           control, smi);
}

void tco_probe(struct platform_devices *d) {
    const struct pci_function *f;
    for (unsigned i = 0; (f = pci_find(0, 0, i)); ++i) {
        if (f->vendor != 0x8086 || f->bus || f->device != 0x1f) continue;
        if (f->function == 0 && f->id == 0x2918) ich9(d, f);
        else if (f->function == 4 && (f->id == 0xa123 || f->id == 0x9d23 || f->id == 0xa2a3))
            pch(d, f);
    }
    if (!base) {
        pc_log("watchdog: no TCO timer SOS2 drives");
        return;
    }
    uint16_t status = tco_in(TCO2_STS);
    pc_log("watchdog: TCO at %x, SMI_EN at %x, no-reboot bit %s%s", base, smi_enable,
           no_reboot ? "mapped" : "not reachable",
           status & SECOND_TO ? "; the last restart was the watchdog's" : "");
    if (status & SECOND_TO) tco_out(TCO2_STS, SECOND_TO);
    start();
}

void tco_feed(void) {
    if (!running || time_us() - fed_at < FEED_US) return;
    fed_at = time_us();
    tco_out(TCO1_STS, TIMEOUT);
    tco_out(TCO_RLD, 1);
}
