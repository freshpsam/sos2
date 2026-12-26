#include "arm.h"
#include "boot/layout.h"
#include "platform.h"
#include "user_abi.h"

static struct machine machine;
static enum cpu_boot_method psci_method;

bool arm_map_device(uintptr_t start, uint32_t size) {
    if (!start || !size || start > UINT32_MAX - (size - 1) ||
        (start < USER_END && (uint64_t)start + size > USER_BASE) ||
        machine.device_count >= sizeof(machine.devices) / sizeof(machine.devices[0]))
        return false;
    machine.devices[machine.device_count++] = (struct machine_mapping){start, size};
    return true;
}

const struct machine *machine_get(void) { return &machine; }

bool machine_discover(const void *dtb, struct platform_devices *d) {
    /* The largest DTB must lie in the board's RAM window before its header
     * is read. */
    uintptr_t at = (uintptr_t)dtb;
    return !(at & 7) &&
           (uint64_t)at - SOS2_RAM_START <= SOS2_RAM_END - SOS2_RAM_START - 2ull * 1024 * 1024 &&
           fdt_discover(dtb, d);
}

bool machine_init(const struct platform_devices *d) {
    machine.timer = arm_board.timer;
    psci_method = d->psci_method;
    for (unsigned i = 0; i < arm_board.device_count; ++i)
        if (!arm_map_device(arm_board.devices[i].start, arm_board.devices[i].size)) return false;
    return !arm_board.map_more || arm_board.map_more(d);
}

enum rtc_kind rtc_kind(void) { return arm_board.clock_kind; }

bool rtc_read(uint32_t *seconds) { return seconds && arm_board.read_clock(seconds); }

const char *machine_restart(void) {
    if (arm_board.restart) return arm_board.restart();
    if (psci_method == CPU_BOOT_HVC || psci_method == CPU_BOOT_SMC)
        (void)arm_psci_call(psci_method, 0x84000009 /* PSCI SYSTEM_RESET */, 0, 0);
    return "This machine did not restart";
}
