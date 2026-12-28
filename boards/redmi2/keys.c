#include "redmi2.h"
#include "soc.h"

/* The volume keys (msm8916-wingtech-wt88047.dts): Volume Up is GPIO 107,
 * low while held, on its pull-up (gpio-keys, set up here as that DT sets
 * it); Volume Down is the PM8916's RESIN, whose bit in the power-on block's
 * status is set while held (pm8941-pwrkey.c's PON_RESIN_N_SET), read
 * through the power driver's PMIC access. */
enum {
    VOLUME_UP = 107,
    PULLED_UP_INPUT = 3, /* GPIO, 2 mA, pull-up, no output */
    PON = 0x008,
    RT_STATUS = 0x10,
    RESIN = 1 << 1
};

int redmi2_volume_held(void) {
    static bool ready;
    if (!ready) {
        update32(REDMI2_PIN(VOLUME_UP), PIN_FIELDS, PULLED_UP_INPUT);
        ready = true;
    }
    uint8_t status;
    bool up = !(read32(REDMI2_PIN(VOLUME_UP) + PIN_IO) & PIN_IN);
    bool down = redmi2_pmic_read(PON, RT_STATUS, &status) && (status & RESIN);
    return up == down ? 0 : up ? 1 : -1;
}
