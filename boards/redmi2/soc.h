#ifndef SOS2_REDMI2_SOC_H
#define SOS2_REDMI2_SOC_H
#include "qcom/io.h"

/* MSM8916's clocks and pins, as several drivers here use them (Linux
 * gcc-msm8916.c, clk-rcg2.c, clk-branch.c, pinctrl-msm8916.c). */
enum {
    CLOCK_OFF = 1u << 31,                           /* a branch's state */
    RCG_FIELDS = 0x1f | 7 << 8 | 3 << 12 | 1 << 20, /* a root's divider, source, mode, HW control */
    GPLL0_STATUS = 0x0182101c,
    GPLL0_ACTIVE = 1 << 17,
    BLSP_AHB = 0x01801008,
    BRANCH_VOTE = 0x01845004,
    BLSP_AHB_VOTE = 1 << 10,
    /* A pin's configuration: pull 1:0 (none, down, keeper, up), function 5:2,
     * drive 8:6 (mA/2 - 1), output enable 9; then its level, in and out. */
    PIN_FIELDS = 0x3ff,
    PIN_OUTPUT = 1 << 9,
    PIN_IO = 4,
    PIN_IN = 1,
    PIN_OUT = 2,
};
#define REDMI2_PIN(gpio) (0x01000000u + 0x1000u * (gpio))

/* A branch on or off, following within limit microseconds. */
static inline bool redmi2_branch(uintptr_t branch, bool on, uint32_t limit) {
    update32(branch, 1, on);
    return wait_bits(branch, CLOCK_OFF, on ? 0 : CLOCK_OFF, limit);
}

/* A root's divider and source, then its update. */
static inline bool redmi2_root(uintptr_t root, uint32_t config, uint32_t limit) {
    update32(root + 4, RCG_FIELDS, config);
    update32(root, 1, 1);
    return wait_bits(root, 1, 0, limit);
}

/* A BLSP1 QUP's I2C clock at the crystal's 19.2 MHz. The vote for the bus
 * clock is shared: only this bit is added, and its parent is never retuned. */
static inline bool redmi2_qup_clock(uintptr_t root) {
    return set_bits(BRANCH_VOTE, BLSP_AHB_VOTE, BLSP_AHB_VOTE) &&
           wait_bits(BLSP_AHB, CLOCK_OFF, 0, 1000) && redmi2_root(root, 1, 1000) &&
           (read32(root + 4) & RCG_FIELDS) == 1 && set_bits(root + 0x20, 1, 1) &&
           wait_bits(root + 0x20, CLOCK_OFF, 0, 1000);
}

static inline bool redmi2_pin(unsigned gpio, uint32_t config) {
    return set_bits(REDMI2_PIN(gpio), PIN_FIELDS, config);
}
#endif
