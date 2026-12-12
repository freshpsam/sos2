#include "arm_machine.h"
#include "platform.h"

static bool describe(struct machine *m, const struct platform_devices *d) {
    /* QEMU virt's GICv2 and the virtual timer's PPI 11 (INTID 27). */
    m->timer = (struct timer_route){0x08000000, 0x08010000, 27, false};
    m->rtc = 0x09010000;
    if (!arm_map_device(m, m->rtc, 0x1000)) return false;
    if (d->power_key && !arm_map_device(m, d->gpio, 0x1000)) return false;
    if (d->virtio_count > MAX_VIRTIO) return false;
    for (size_t i = 0; i < d->virtio_count; ++i)
        if (!arm_map_device(m, d->virtio[i], 0x200)) return false;
    return arm_map_gicv2(m);
}

static bool read_clock(uint32_t *seconds) {
    uintptr_t rtc = machine_get()->rtc;
    if (!rtc) return false;
    *seconds = mmio_read32(rtc);
    return true;
}

const struct arm_board arm_board = {
    .describe = describe, .clock_kind = RTC_UNIX, .read_clock = read_clock,
};
