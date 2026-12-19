#ifndef SOS2_ARM_MACHINE_H
#define SOS2_ARM_MACHINE_H
#include "machine.h"

/* The linked ARM board describes its interrupt controller, MMIO and clock.
 * A board with its own restart operation overrides the firmware's PSCI reset. */
struct arm_board {
    bool (*describe)(struct machine *, const struct platform_devices *);
    enum rtc_kind clock_kind;
    bool (*read_clock)(uint32_t *);
    const char *(*restart)(void);
};
extern const struct arm_board arm_board;

/* Apply the same address, user-window and table-capacity checks to every mapping. */
bool arm_map_device(struct machine *, uintptr_t start, uint32_t size);
bool arm_map_gicv2(struct machine *);
#endif
