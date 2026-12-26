#include "gic.h"
#include "platform.h"
#define read32  mmio_read32
#define write32 mmio_write32

/* ARM GICv2's Non-secure interface. The phones' qcom,msm-qgic2 is matched as
 * the Linux qgic2 binding does, without ARM's optional peripheral identity
 * layout.
 * https://documentation-service.arm.com/static/5f8ff21df86e16515cdbfafe
 * https://github.com/torvalds/linux/blob/master/drivers/irqchip/irq-gic.c */
enum {
    D_CTLR = 0,
    D_TYPER = 4,
    D_ENABLE = 0x100,
    D_DISABLE = 0x180,
    D_PENDING = 0x200,
    D_CLEAR = 0x280,
    D_ACTIVE = 0x300,
    D_PRIORITY = 0x400,
    D_TARGETS = 0x800,
    D_CONFIG = 0xc04,
    D_SGIR = 0xf00,
    D_CPENDSGIR = 0xf10,
    D_PIDR2 = 0xfe8,
    C_CTLR = 0,
    C_PMR = 4,
    C_IAR = 0xc,
    C_EOIR = 0x10,
    C_RPR = 0x14,
    C_HPPIR = 0x18
};
static uintptr_t distributor, interface, priorities;
static unsigned interrupt, banks, shift;
static uint32_t bit, edge;

/* What a CPU's set-up finds, and puts back if it fails. */
struct found {
    uint32_t enabled[32], distributor, cpu, pmr, priority, config, running;
    uint64_t compare; /* the timer's */
};

static const char *with(const char *reason, uint32_t value) {
    static char detail[80];
    hex_digits(stpcpy(stpcpy(detail, reason), " 0x"), value, 8);
    return detail;
}

const char *gic_identify(const struct timer_route *route) {
    distributor = route->distributor;
    interface = route->cpu;
    interrupt = route->interrupt;
    if (!route->qcom && (read32(distributor + D_PIDR2) & 0xf0) != 0x20)
        return "GICv2 not identified";
    uint32_t typer = read32(distributor + D_TYPER);
    if (typer == UINT32_MAX) return "interrupt controller unavailable";
    banks = (typer & 31) + 1;
    bit = 1u << interrupt;
    edge = 2u << ((interrupt - 16) * 2);
    priorities = distributor + D_PRIORITY + (interrupt & ~3u);
    shift = (interrupt & 3u) * 8;
    return 0;
}

static const char *boot_state(struct found *was) {
    was->compare = arch_timer_compare();
    if (read32(distributor + D_PENDING) & bit)
        return with("inherited pending timer IRQ", interrupt);
    was->running = read32(interface + C_RPR) & 255;
    /* A priority-dropped interrupt can still be active in split EOI mode.
     * Refuse that inherited state before changing the CPU's EOI policy. */
    for (unsigned i = 0; i < banks; ++i) {
        uint32_t active = read32(distributor + D_ACTIVE + 4 * i);
        if (active) return with("inherited active IRQ", 32 * i + (unsigned)__builtin_ctz(active));
    }
    was->distributor = read32(distributor + D_CTLR);
    was->cpu = read32(interface + C_CTLR);
    was->pmr = read32(interface + C_PMR);
    was->priority = read32(priorities);
    was->config = read32(distributor + D_CONFIG);
    for (unsigned i = 0; i < banks; ++i) was->enabled[i] = read32(distributor + D_ENABLE + 4 * i);
    /* The boot CPU owns Non-secure interrupt delivery. Disable inherited
     * device IRQs until an SOS2 driver claims them; Secure Group0 is untouched
     * by these Non-secure bank accesses. SGIs cannot be disabled here. */
    for (unsigned i = 0; i < banks; ++i)
        write32(distributor + D_DISABLE + 4 * i, i ? UINT32_MAX : 0xffff0000u);
    return 0;
}

/* GICv2 SGIs/PPIs and the CPU interface are banked. Never reinitialize the
 * distributor or touch an SPI here: CPU 0 already owns those registers. */
static const char *secondary_state(struct found *was) {
    if (read32(distributor + D_ACTIVE) || (read32(distributor + D_PENDING) & bit))
        return "inherited IRQ";
    was->enabled[0] = read32(distributor + D_ENABLE);
    was->config = read32(distributor + D_CONFIG);
    was->priority = read32(priorities);
    was->cpu = read32(interface + C_CTLR);
    was->pmr = read32(interface + C_PMR);
    was->running = read32(interface + C_RPR) & 255;
    was->compare = arch_timer_compare();
    write32(distributor + D_DISABLE, 0xffff0000u);
    return 0;
}

static const char *enable(const struct found *was, bool first) {
    /* GICv2's idle RPR can be 0xff OR the largest implemented priority. Its
     * Non-secure view also shifts away the Secure priority bit (IHI 0048B,
     * 4.4.6 and Glossary "Idle priority"). A literal RPR==0xff rejects valid
     * qgic2 handoffs. Measure writable priority bits using only our disabled,
     * inactive PPI; RPR itself cannot tell us the implemented priority width.
     * Neighboring priorities are preserved and failure restores this word. */
    write32(priorities, was->priority | (255u << shift));
    barrier();
    uint32_t mask = (read32(priorities) >> shift) & 255, absent = mask ^ 255;
    /* GICv2 has at least four priority bits, or three in the Non-secure view.
     * Implemented bits must be contiguous from the most significant bit. */
    if ((mask & 0xe0) != 0xe0 || (absent & (absent + 1)))
        return with("invalid GIC priority mask", mask);
    if (was->running != 255 && was->running != mask)
        return with("non-idle GIC running priority", was->running);
    /* SGI 0 is the legacy Qualcomm cold-boot wakeup. It is not an OS IPI. */
    if (!first) write32(distributor + D_CPENDSGIR, 255);
    write32(distributor + D_CONFIG, was->config & ~edge);
    write32(priorities, (was->priority & ~(255u << shift)) | (0x80u << shift));
    write32(interface + C_PMR, 255);
    /* Combined priority-drop/deactivation, preserving bypass and other bits. */
    write32(interface + C_CTLR, (was->cpu & ~(1u << 9)) | 1);
    if (first) write32(distributor + D_CTLR, was->distributor | 1);
    write32(distributor + D_ENABLE, bit);
    barrier();
    if (!(read32(distributor + D_ENABLE) & bit) || !(read32(distributor + D_CTLR) & 1) ||
        !(read32(interface + C_CTLR) & 1) || (read32(interface + C_CTLR) & (1u << 9)) ||
        (read32(distributor + D_CONFIG) & edge))
        return "interrupt configuration denied";
    return 0;
}

const char *gic_cpu_init(bool first) {
    struct found was = {0};
    const char *error = first ? boot_state(&was) : secondary_state(&was);
    if (error) return error;
    error = enable(&was, first);
    if (!error) error = timer_routed(was.compare);
    if (!error) return 0;
    for (unsigned i = 0; i < (first ? banks : 1); ++i) {
        write32(distributor + D_DISABLE + 4 * i, i ? UINT32_MAX : 0xffff0000u);
        write32(distributor + D_ENABLE + 4 * i, was.enabled[i]);
    }
    write32(distributor + D_CONFIG, was.config);
    write32(priorities, was.priority);
    write32(interface + C_PMR, was.pmr);
    write32(interface + C_CTLR, was.cpu);
    if (first) write32(distributor + D_CTLR, was.distributor);
    barrier();
    return error;
}

uint32_t gic_offered(void) { return read32(interface + C_HPPIR) & 1023; }

void gic_timer_clear(void) { write32(distributor + D_CLEAR, bit); }

const char *gic_timer_gone(void) {
    if (read32(distributor + D_PENDING) & bit) return "timer pending state did not clear";
    return gic_offered() == GIC_NONE ? 0 : "unexpected inherited interrupt";
}

uint32_t gic_acknowledge(void) { return read32(interface + C_IAR); }

void gic_end(uint32_t acknowledged) { write32(interface + C_EOIR, acknowledged); }

/* Addressed to the CPU interface's bit that GICD_ITARGETSR0 reads back per
 * CPU. */
uint64_t gic_wake_init(void) {
    uintptr_t priority = distributor + D_PRIORITY;
    write32(priority, (read32(priority) & ~(255u << 8 * WAKE_SGI)) | 0x80u << 8 * WAKE_SGI);
    gic_wake_clear();
    write32(distributor + D_ENABLE, 1u << WAKE_SGI);
    uint32_t route = (read32(distributor + D_TARGETS) & 255) << 16 | WAKE_SGI;
    gic_wake(route);
    barrier();
    return route;
}

void gic_wake(uint64_t route) { write32(distributor + D_SGIR, (uint32_t)route); }

void gic_wake_clear(void) { write32(distributor + D_CPENDSGIR, 255u << 8 * WAKE_SGI); }
