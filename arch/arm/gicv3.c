#include "gic.h"
#include "platform.h"
#include "smp.h"
#define read32  mmio_read32
#define write32 mmio_write32

/* GICv3 (the tablet's MT8768): the CPU interface is in system registers and
 * each CPU's SGIs and PPIs are in its own redistributor, found by affinity.
 * Firmware keeps Secure configuration; SOS2 needs affinity routing and the
 * timer PPI in Non-secure Group 1. With two security states the Non-secure
 * GICD_CTLR names bits 1 and 4 EnableGrp1A and ARE_NS; with one, EnableGrp1
 * and ARE.
 * https://developer.arm.com/documentation/ihi0069/latest
 * https://github.com/torvalds/linux/blob/master/drivers/irqchip/irq-gic-v3.c */
enum {
    D_CTLR = 0,
    D_TYPER = 4,
    D_DISABLE = 0x180,
    D_PIDR2 = 0xffe8,
    R_CTLR = 0,
    R_TYPER = 8,
    R_WAKER = 0x14,
    R_SGI = 0x10000,
    S_IGROUPR0 = 0x80,
    S_ISENABLER0 = 0x100,
    S_ICENABLER0 = 0x180,
    S_ICPENDR0 = 0x280,
    S_ISACTIVER0 = 0x300,
    S_IPRIORITYR = 0x400,
    S_ICFGR1 = 0xc04
};
static struct timer_route gic;
static uintptr_t frames[CPU_MAX]; /* each CPU's SGI frame */

#define icc_read(name) \
    ({ \
        uint64_t value; \
        __asm__ volatile("mrs %0, " #name : "=r"(value)); \
        value; \
    })
#define icc_write(name, value) \
    __asm__ volatile("msr " #name ", %0" : : "r"((uint64_t)(value)) : "memory")

static uintptr_t frame(void) { return frames[arch_cpu_local()->index]; }

static bool settled(uintptr_t address, uint32_t busy) {
    for (unsigned n = 0; n < 1000000; ++n)
        if (!(read32(address) & busy)) return true;
    return false;
}

const char *gic_identify(const struct timer_route *route) {
    gic = *route;
    return (read32(gic.distributor + D_PIDR2) >> 4 & 15) < 3 ? "GICv3 not identified" : 0;
}

static const char *distributor_init(void) {
    /* Affinity routing first: its group enables must be off before changing
     * ARE. Bits 0:1 cover the Non-secure Group 1 alias in legacy mode, or
     * both groups with one security state; Non-secure accesses leave Secure
     * configuration alone. RWP must clear before setting ARE. */
    uint32_t control = read32(gic.distributor + D_CTLR);
    if (!(control & 0x10)) {
        write32(gic.distributor + D_CTLR, control & ~3u);
        if (!settled(gic.distributor + D_CTLR, 1u << 31)) return "GICv3 distributor busy";
        control = read32(gic.distributor + D_CTLR);
        if (control & 3) return "GICv3 refused group disable";
        write32(gic.distributor + D_CTLR, control | 0x10);
        if (!settled(gic.distributor + D_CTLR, 1u << 31)) return "GICv3 distributor busy";
    }
    /* Inherited SPIs stay off until an SOS2 driver claims them, as on GICv2;
     * Non-secure writes leave Secure interrupts alone. Then Group 1. */
    unsigned lines = (read32(gic.distributor + D_TYPER) & 31) + 1;
    for (unsigned i = 1; i < lines; ++i) write32(gic.distributor + D_DISABLE + 4 * i, UINT32_MAX);
    if (!settled(gic.distributor + D_CTLR, 1u << 31)) return "GICv3 distributor busy";
    write32(gic.distributor + D_CTLR, read32(gic.distributor + D_CTLR) | 2);
    if (!settled(gic.distributor + D_CTLR, 1u << 31) ||
        (read32(gic.distributor + D_CTLR) & 0x12) != 0x12)
        return "GICv3 refused affinity routing or Group 1";
    return 0;
}

/* This CPU's redistributor, or 0. */
static uintptr_t redistributor(void) {
    uint32_t affinity = arch_cpu_affinity();
    for (uintptr_t at = gic.redistributor;
         at - gic.redistributor <= gic.redistributor_size - 0x20000;) {
        uint32_t typer = read32(at + R_TYPER);
        if (read32(at + R_TYPER + 4) == affinity) return at;
        if (typer & (1u << 4)) break;                /* Last */
        at += typer & (1u << 1) ? 0x40000 : 0x20000; /* GICv4 adds two frames */
    }
    return 0;
}

/* Wakes this CPU's redistributor and routes the timer PPI to the
 * system-register CPU interface. */
const char *gic_cpu_init(bool first) {
    static const char unavailable[] = "GICv3 redistributor unavailable";
    const char *error = first ? distributor_init() : 0;
    if (error) return error;
    uintptr_t at = redistributor(), sgi = at + R_SGI;
    if (!at) return unavailable;
    write32(at + R_WAKER, read32(at + R_WAKER) & ~2u); /* ProcessorSleep */
    if (!settled(at + R_WAKER, 4)) return unavailable; /* ChildrenAsleep */
    icc_write(icc_sre_el1, icc_read(icc_sre_el1) | 1);
    __asm__ volatile("isb");
    if (!(icc_read(icc_sre_el1) & 1)) return unavailable;
    uint32_t bit = 1u << gic.interrupt, edge = 2u << ((gic.interrupt - 16) * 2);
    if (read32(sgi + S_ISACTIVER0) & bit) return unavailable;
    /* Inherited PPIs stay off until an SOS2 driver claims them; SGIs stay. */
    write32(sgi + S_ICENABLER0, 0xffff0000u);
    if (!settled(at + R_CTLR, 1u << 3)) return unavailable; /* RWP */
    /* Group 1. With two security states (the tablet's firmware) this register
     * is Secure, reads as zero and ignores the write, and the firmware has
     * already made the PPIs Non-secure Group 1. Only such an interrupt can be
     * enabled from here and reach ICC_HPPIR1_EL1 (timer_routed). */
    write32(sgi + S_IGROUPR0, read32(sgi + S_IGROUPR0) | bit);
    uintptr_t priorities = sgi + S_IPRIORITYR + (gic.interrupt & ~3u);
    unsigned shift = (gic.interrupt & 3u) * 8;
    write32(priorities, (read32(priorities) & ~(255u << shift)) | (0xa0u << shift));
    write32(sgi + S_ICFGR1, read32(sgi + S_ICFGR1) & ~edge);
    write32(sgi + S_ICPENDR0, bit);
    icc_write(icc_pmr_el1, 255);
    icc_write(icc_bpr1_el1, 0);
    icc_write(icc_ctlr_el1, icc_read(icc_ctlr_el1) & ~(uint64_t)2); /* EOImode 0 */
    icc_write(icc_igrpen1_el1, 1);
    __asm__ volatile("isb");
    write32(sgi + S_ISENABLER0, bit);
    barrier();
    if (!(read32(sgi + S_ISENABLER0) & bit) || (read32(sgi + S_ICFGR1) & edge)) return unavailable;
    frames[arch_cpu_local()->index] = sgi;
    return timer_routed(arch_timer_compare());
}

uint32_t gic_offered(void) { return (uint32_t)icc_read(icc_hppir1_el1) & 0xffffff; }

void gic_timer_clear(void) { write32(frame() + S_ICPENDR0, 1u << gic.interrupt); }

/* The redistributor tells the CPU interface asynchronously. */
const char *gic_timer_gone(void) {
    if (timer_offered(GIC_NONE, arch_counter_synchronized())) return 0;
    return "timer pending state did not clear";
}

uint32_t gic_acknowledge(void) { return (uint32_t)icc_read(icc_iar1_el1); }

void gic_end(uint32_t acknowledged) { icc_write(icc_eoir1_el1, acknowledged); }

/* In Group 1, and addressed to the CPU's affinity through ICC_SGI1R_EL1. */
uint64_t gic_wake_init(void) {
    uintptr_t sgi = frame();
    uint32_t affinity = arch_cpu_affinity();
    if ((affinity & 255) >= 16) return 0; /* beyond a target list without range selectors */
    write32(sgi + S_IGROUPR0, read32(sgi + S_IGROUPR0) | 1u << WAKE_SGI);
    write32(sgi + S_IPRIORITYR,
            (read32(sgi + S_IPRIORITYR) & ~(255u << 8 * WAKE_SGI)) | 0xa0u << 8 * WAKE_SGI);
    gic_wake_clear();
    write32(sgi + S_ISENABLER0, 1u << WAKE_SGI);
    barrier();
    uint64_t route = (uint64_t)(affinity >> 16) << 32 | WAKE_SGI << 24 |
                     (affinity >> 8 & 255) << 16 | 1u << (affinity & 15);
    gic_wake(route);
    return route;
}

void gic_wake(uint64_t route) {
    icc_write(icc_sgi1r_el1, route);
    __asm__ volatile("isb");
}

void gic_wake_clear(void) { write32(frame() + S_ICPENDR0, 1u << WAKE_SGI); }
