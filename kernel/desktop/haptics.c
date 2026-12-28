#include "haptics.h"
#include "platform.h"
#include "board.h"

/* Tap feedback as Android gives it for keys: one pulse as the finger lands,
 * none on release or for a held key's repeats (PhoneWindowManager's
 * VIRTUAL_KEY on a virtual key's press; LatinIME's onPressKey, repeat count
 * 0). On a vibrator without prebaked effects, like this handset's, Android
 * 10 plays both as config_virtualKeyVibePattern and
 * config_keyboardTapVibePattern, which PM8916 phones tune to 18 to 35 ms
 * pulses: this handset's LineageOS build 28 ms at its 3.0 V, the Moto G 2015
 * 25 to 35 ms at 2.4 V (the level Motorola's driver uses for pulses under
 * 60 ms), the Wileyfox Swift 18 to 20 ms (AOSP's defaults: 10 ms, a 20 ms
 * pause and 30 ms; 40 ms). A tap here is shorter than all of them, 15 ms at
 * the handset's own 3.0 V: a coin motor gathers speed over tens of ms, so a
 * shorter pulse is a lighter tick. Much shorter ones, like the 5 to 12 ms
 * clicks AOSP specifies for actuators with overdrive and braking, would
 * hardly be felt.
 * From LineageOS 17.1 (https://github.com/LineageOS), the config.xml under
 * overlay/frameworks/base/core/res/res/values of android_device_wingtech_wt88047,
 * android_device_motorola_osprey and android_device_wileyfox_crackling, and
 * android_kernel_motorola_msm8916's arch/arm/boot/dts/qcom/msm8916-osprey.dtsi;
 * from AOSP's android10-release, core/res/res/values/config.xml, and
 * https://source.android.com/docs/core/interaction/haptics/haptics-constants-primitives
 *
 * CPU 0 runs its loop with interrupts masked, so only the loop ends a pulse,
 * and one of its steps, process_step, can hold CPU 0 for tens of ms (a
 * service worker job, such as a jitterentropy chunk or a PBKDF2 hash). So a
 * tap starts at the next poll, and the loop waits the pulse out, still
 * publishing the display, before process_step: no pulse spans it, nor the
 * brake that follows it where the motor has one (the Nexus 5's, driving it
 * backwards for 15 ms), which must end on time. A stop that fails is tried
 * again every 20 ms until it works. */
enum { TAP_US = 15000, RETRY_US = 20000 };

/* A pulse is on until due, or its brake is, or a stop failed, to be tried
 * again at due. A requested tap waits for the next poll. */
static enum { QUIET, RUNNING, BRAKING, STUCK } state;
static bool ready, requested;
static uint64_t due;

static void stop(uint64_t now) {
    state = board_drivers.vibrator_run(false) ? QUIET : STUCK;
    due = now + RETRY_US;
}

void haptics_init(void) {
    ready = board_drivers.vibrator_init && board_drivers.vibrator_init();
}

/* A tap during a pulse gets the next one. */
void haptics_tap(void) {
    if (ready && state != STUCK) requested = true;
}

bool haptics_poll(void) {
    if (state == QUIET && !requested) return false;
    uint64_t now = time_us();
    if (state != QUIET) {
        if (now < due) return state != STUCK;
        uint32_t us =
            state == RUNNING && board_drivers.vibrator_brake ? board_drivers.vibrator_brake() : 0;
        if (us) {
            state = BRAKING;
            due = now + us;
            return true;
        }
        stop(now);
        return false;
    }
    requested = false;
    state = RUNNING;
    due = now + TAP_US;
    /* A start that failed may still have started the motor: the stop is checked. */
    (void)board_drivers.vibrator_run(true);
    return true;
}

/* At once, without the brake. */
void haptics_stop(void) {
    requested = false;
    if (state == RUNNING || state == BRAKING) stop(time_us());
}

bool haptics_quiet(void) { return state == QUIET; }

/* Once: a fault in this stop panics again. */
void haptics_panic(void) {
    static bool tried;
    if (tried || state == QUIET) return;
    tried = true;
    (void)board_drivers.vibrator_run(false);
}
