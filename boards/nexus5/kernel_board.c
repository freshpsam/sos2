#include "board.h"
#include "usb/fastboot.h"
#include "audio/volume_keys.h"
#include "platform.h"
#include "desktop/display.h"
#include "desktop/page_host.h"
#include "nexus5.h"
#include "wifi/device.h"
#include "process/process.h"
#include "smp.h"
#include "usb/host.h"

/* The Nexus 5's part of the kernel's start and main loop (kernel/main.c):
 * the stock bootloader's handoff, the panel kept fed with frames and the USB
 * link answering from the first frame (through the long boot work too), the
 * CPUs' faster clocks before it and their rise while pages work, touch, and
 * a USB keyboard or mouse in an OTG adapter (usb_host.c).
 * Its standby: touch asleep, the backlight off and the panel asleep, Wi-Fi's
 * radio off once quiet, all CPU clocks and the L2 at 300 MHz. */
static const char *usb; /* why the USB link is unavailable, or NULL */

/* Long boot work keeps sending the panel what the screen holds, and keeps
 * the USB link answering. */
static void boot_frames(enum boot_phase, uint32_t, uint32_t) {
    nexus5_display_poll();
    nexus5_usb_poll();
}

const char *board_handoff(struct platform_devices *d) { return nexus5_handoff(d); }

static void before_pages(struct platform_devices *, struct framebuffer *) {
    boot_progress_set_handler(boot_frames);
    /* The faster clocks before the long work of expanding the resources. */
    (void)nexus5_cpu_clock_init();
    nexus5_gpu_idle_handoff();
    /* The USB link, connected once polls run often (before process_init):
     * fastboot from the computer. */
    usb = nexus5_usb_init();
}

void board_pages_ready(struct platform_devices *, struct framebuffer *screen) {
    desktop_bar_device_error(BAR_DEVICE_USB_LINK, usb);
    usb_desktop_init(screen);
    page_host_render();
    display_poll();
    barrier();
    nexus5_usb_connect();
}

bool board_processes_ready(const struct platform_devices *, const struct framebuffer *screen) {
    desktop_bar_device_error(BAR_DEVICE_TOUCH, nexus5_touch_init(screen->width, screen->height));
    /* The main loop polls the panel and the link from here on; allocations
     * then must not (kernel/board.h). */
    boot_progress_set_handler(0);
    nexus5_cpu_idle_init(smp_online());
    nexus5_cpu_clock_touch();
    return false;
}

static void poll(void) {
    nexus5_usb_poll();
    nexus5_usb_host_poll();
    nexus5_emmc_poll();
}

enum board_power board_power_poll(void) {
    return nexus5_power_key_pressed() ? BOARD_POWER_PRESSED : BOARD_POWER_NONE;
}

void board_input(struct pointer_event *event) {
    struct touch_frame frame = {0};
    bool primary = nexus5_touch_poll(event, page_host_touch_wanted() ? &frame : 0);
    if (primary || (frame.state == TOUCH_FRAME_REPORT && frame.active))
        nexus5_cpu_clock_touch();
    page_host_touch(&frame, primary ? event : 0);
    usb_desktop_poll();
    nexus5_cpu_clock_poll(process_user_us());
    volume_keys_poll(nexus5_volume_held);
}

void board_screen_standby(bool on, struct pointer_event *cancel) {
    usb_desktop_standby(on);
    if (on) {
        *cancel = (struct pointer_event){.cancelled = true};
        display_blank();
        nexus5_touch_standby(true);
        nexus5_backlight(false);
        nexus5_display_standby(true);
        return;
    }
    nexus5_display_standby(false);
    nexus5_backlight(true);
    nexus5_touch_standby(false);
}

static void system_standby(bool on) {
    nexus5_usb_host_standby(on);
    if (on) {
        wifi_device_standby(true);
        nexus5_cpu_clock_standby(true);
        return;
    }
    nexus5_cpu_clock_standby(false);
    wifi_device_standby(false);
}

static void panic_recovery(const char *, uint32_t affinity, uint32_t frequency) {
    /* On CPU 0 the USB link stays up, started now if it was not yet: the
     * computer can restart the phone into its bootloader. Its waits read the
     * timer, as the vibrator's do. */
    if (!affinity && frequency && nexus5_usb_rescue()) {
        fastboot_panic();
        for (;;) nexus5_usb_poll();
    }
}

const struct board_drivers board_drivers = {
    .before_pages = before_pages, .poll = poll, .system_standby = system_standby,
    .display_poll = nexus5_display_poll, .frame_damaged = nexus5_display_damage,
    .display_flush = nexus5_display_flush,
    .battery_read = nexus5_battery_read,
    .vibrator_init = nexus5_vibrator_init, .vibrator_run = nexus5_vibrator_run,
    .vibrator_brake = nexus5_vibrator_brake, .panic_recovery = panic_recovery,
};
