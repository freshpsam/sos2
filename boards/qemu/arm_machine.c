#include "arm/arm.h"
#include "platform.h"

enum { GICD = 0x08000000, GICC = 0x08010000, RTC = 0x09010000 };

static const struct machine_mapping devices[] = {{GICD, 0x1000}, {GICC, 0x2000}, {RTC, 0x1000}};

static bool map_more(const struct platform_devices *d) {
    if (d->power_key_gpio && !arm_map_device(d->power_key_gpio, 0x1000)) return false;
    if (d->virtio_count > MAX_VIRTIO) return false;
    for (size_t i = 0; i < d->virtio_count; ++i)
        if (!arm_map_device(d->virtio[i], 0x200)) return false;
    return true;
}

static bool read_clock(uint32_t *seconds) {
    *seconds = mmio_read32(RTC);
    return true;
}

/* QEMU virt's GICv2 and the virtual timer's PPI 11 (INTID 27). */
const struct arm_board arm_board = {
    .timer = {GICD, GICC, 27, false},
    .devices = devices, .device_count = sizeof(devices) / sizeof(*devices), .map_more = map_more,
    .clock_kind = RTC_UNIX, .read_clock = read_clock,
};
