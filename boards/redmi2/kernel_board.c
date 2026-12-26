#include "board.h"
#include "redmi2.h"
#include "platform.h"
#include "desktop/page_host.h"
#include "desktop/haptics.h"
#include "process/kernel_io.h"
#include "machine.h"
#include "smp.h"
#include "process/process.h"
#include "audio/volume_keys.h"
#include "wifi/device.h"
#include "boot/memory.h"
#include "usb/host.h"

/* The Redmi 2's part of the kernel's start and main loop (kernel/main.c):
 * lk2nd's verified handoff and its startup screen, the power driver's
 * screen changes, the touch screen, the keys and the volume keys, and a USB
 * keyboard or mouse in an OTG adapter (usb_host.c). Its
 * standby: the backlight off, then the panel asleep, held in reset, the
 * touch controller asleep, Wi-Fi's power saving in its firmware, an idle
 * GPU's clocks stopped, the idle secondary CPUs and then CPU 0 powered down
 * and the CPU cluster at 200 MHz; once Wi-Fi's radio is off, the sound
 * hardware is off (3 s after the last frame) and the power key's interrupt
 * is armed, the whole chip sleeps 10 s at a time (cpu_power.c; 1 s polls
 * where it cannot), and a press or release wakes it at once. While it sleeps, the
 * panel's, touch controller's and motion sensor's supply (L17) is off
 * (rails.c), so waking puts the motion sensor back to sleep. */
enum { STANDBY_IDLE_US = 1000000, STANDBY_DEEP_US = 10000000, KEY_SETTLE_US = 1000 };

/* A whole-chip sleep since the motion sensor last went back to sleep: each
 * chip wake powers it up running (L17, rails.c). */
static bool chip_slept;

/* 1 s once nothing needs the 20 ms polls: CPU 0 powers down, Wi-Fi's radio
 * is off (or there is no Wi-Fi), the GPU rests, no service job is part way
 * (an eMMC write yields while the card programs), no vibrator stop waits to
 * be tried again, the sound hardware is off, and the key's interrupt is
 * armed with no press or release being debounced and its shared line low. */
static uint32_t standby_sleep_us(void) {
    bool quiet = redmi2_cpu0_wake_irq() && redmi2_power_key_irq() &&
                 redmi2_wifi_standby_settled() && redmi2_adreno_resting() && !kernel_io_busy() &&
                 haptics_quiet() && redmi2_power_quiet() && redmi2_audio_quiet() &&
                 !redmi2_cpu0_source_raised();
    return quiet ? STANDBY_IDLE_US : BOARD_STANDBY_POLL_US;
}

/* After a long sleep the key's line did not end: an edge latched since, with
 * the line still low once the arbiter has had time to raise it, never
 * reached CPU 0, so the power driver takes it now. An edge just after CPU 0
 * woke is latched too, but raises the line, so the line is read after the
 * latch. */
static void standby_key_check(void) {
    if (redmi2_cpu0_source_seen() || !redmi2_power_key_latched()) return;
    for (uint64_t start = time_us(); time_us() - start < KEY_SETTLE_US;)
        if (redmi2_cpu0_source_raised()) return;
    redmi2_power_key_missed();
}

/* lk2nd's handoff: the Redmi 2's own device tree and lk2nd's
 * simple-framebuffer, inside a memory reservation. */
const char *board_handoff(struct platform_devices *d) {
    if (!d->framebuffer_size) return "lk2nd framebuffer handoff missing";
    /* The portrait panel shows the desktop landscape (sdk/include/sos2/graphics.h). */
    d->framebuffer.turned = true;
    const char *error = boot_handoff_screen(d, true);
    return error || d->board_tree ? error : "device tree is not Redmi 2 wt88047";
}

void board_pages_ready(struct platform_devices *, struct framebuffer *screen) {
    redmi2_startup_begin(screen);
    desktop_bar_device_error(BAR_DEVICE_TOUCH, redmi2_touch_init(screen->width, screen->height)
                                                   ? 0
                                                   : "touch screen: the controller did not start");
    usb_desktop_init(screen);
    redmi2_power_init();
    redmi2_display_init();
}

bool board_processes_ready(const struct platform_devices *, const struct framebuffer *screen) {
    (void)screen;
    /* The loading screen's services, their buffers with them, come first. */
    redmi2_startup_wait_wifi();
    redmi2_adreno_init();
    redmi2_cpu0_wake_source(redmi2_power_key_irq()); /* CPU 0's power-down is ready now. */
    redmi2_chip_sleep_init();
    redmi2_idle_devices_init();
    redmi2_startup_end();
    page_host_redraw();
    if (redmi2_power_screen_on()) page_host_render();
    /* The screen may have been turned off during startup. */
    return !redmi2_power_screen_on();
}

static void poll(void) {
    redmi2_usb_host_poll();
    redmi2_cpu_clock_poll(process_user_us());
}

void board_input(struct pointer_event *event) {
    struct touch_frame frame = {0};
    enum redmi2_touch touch = redmi2_touch_poll(event, page_host_touch_wanted() ? &frame : 0);
    page_host_touch(&frame, touch == REDMI2_TOUCH_POINTER ? event : 0);
    if (touch == REDMI2_TOUCH_KEY) haptics_tap();
    else if (touch == REDMI2_TOUCH_HOME) page_host_home();
    usb_desktop_poll();
    volume_keys_poll(redmi2_volume_held);
}

void board_screen_standby(bool on, struct pointer_event *cancel) {
    usb_desktop_standby(on);
    if (on) {
        redmi2_touch_suspend(cancel);
        redmi2_display_standby(true);
        return;
    }
    redmi2_display_standby(false);
    redmi2_chip_sleep_standby(false);
    redmi2_idle_devices_wake(); /* The motion sensor back to sleep soon. */
    redmi2_touch_resume();
}

static void system_standby(bool on) {
    if (on) {
        chip_slept = false;
        arm_smp_sleep();
        wifi_device_standby(true);
        redmi2_cpu_clock_standby(true);
        redmi2_chip_sleep_standby(true);
        redmi2_usb_host_standby(true);
        return;
    }
    redmi2_usb_host_standby(false);
    redmi2_cpu_clock_standby(false);
    arm_smp_wake();
    wifi_device_standby(false);
}

static void standby_sleep(void) {
    uint32_t sleep_us = standby_sleep_us();
    if (sleep_us == STANDBY_IDLE_US && redmi2_chip_sleep(STANDBY_DEEP_US)) chip_slept = true;
    else {
        /* Staying up with L17 on: the motion sensor a chip wake powered up
         * goes back to sleep. */
        if (chip_slept) {
            chip_slept = false;
            redmi2_idle_devices_wake();
        }
        cpu_sleep_us(sleep_us);
    }
    redmi2_idle_devices_poll();
    if (sleep_us == STANDBY_IDLE_US) standby_key_check();
}

const struct board_drivers board_drivers = {
    .poll = poll, .after_frame = redmi2_idle_devices_poll,
    .system_standby = system_standby, .standby_sleep = standby_sleep,
    .battery_read = redmi2_battery_read, .battery_cell = &redmi2_battery_cell,
    .vibrator_init = redmi2_vibrator_init, .vibrator_run = redmi2_vibrator_run,
};
