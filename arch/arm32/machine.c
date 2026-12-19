#include "arm_machine.h"
#include "platform.h"
#include "user_abi.h"

static struct machine machine;
static enum cpu_boot_method psci_method;

bool arm_map_device(struct machine *m, uintptr_t start, uint32_t size) {
    if (!start || !size || start > UINT32_MAX - (size - 1) ||
        (start < USER_END && (uint64_t)start + size > USER_BASE) ||
        m->device_count >= sizeof(m->devices) / sizeof(m->devices[0]))
        return false;
    m->devices[m->device_count++] = (struct machine_mapping){start, size};
    return true;
}

bool arm_map_gicv2(struct machine *m) {
    return arm_map_device(m, m->timer.distributor, 0x1000) && arm_map_device(m, m->timer.cpu, 0x2000);
}

const struct machine *machine_get(void) { return &machine; }

bool machine_init(const struct platform_devices *d) {
    machine = (struct machine){0};
    if (!d) return false;
    psci_method = d->psci_method;
    return arm_board.describe(&machine, d);
}

enum rtc_kind rtc_kind(void) { return arm_board.clock_kind; }

bool rtc_read(uint32_t *seconds) { return seconds && arm_board.read_clock(seconds); }

const char *machine_restart(void) {
    if (arm_board.restart) return arm_board.restart();
    if (psci_method == CPU_BOOT_HVC || psci_method == CPU_BOOT_SMC)
        (void)arm_psci_call(psci_method, 0x84000009 /* PSCI SYSTEM_RESET */, 0, 0);
    return "This machine did not restart";
}
