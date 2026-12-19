#include "kernel_board.h"
#include "board_drivers.h"
#include "fastboot.h"
#include "platform.h"
#include "audio.h"
#include "display.h"
#include "page_host.h"
#include "process.h"
#include "boot_progress.h"
#include "machine.h"
#include "smp.h"
#include "gta7lite.h"
#include "wifi_setup.h"
#include "wifi_device.h"
#include "usb_host.h"

/* The Galaxy Tab A7 Lite's part of the kernel's start and main loop
 * (kernel/main.c): LK's handoff with its watchdog fed throughout, the USB
 * link from the first frame, touch, the volume keys, the CPUs' clocks, and a
 * USB keyboard or mouse in the USB-C port (typec.c, usb_host.c).
 * Its standby: the panel and touch asleep, the CPUs back at LK's clocks,
 * the idle secondary CPUs powered down, Wi-Fi's power saving. */
extern char __image_start[], __image_end[];

/* The volume keys step the level of the output in use, which the header
 * shows, as it shows the output's level when a plug goes in or out. */
static void volume_poll(void) {
    static bool headphones;
    int step = gta7lite_volume_key();
    bool plugged = audio_headphones();
    if (!step && plugged == headphones) return;
    headphones = plugged;
    page_host_volume(audio_volume_step(step), AUDIO_VOLUME_STEPS, plugged);
}

/* Long boot work (expanding the ramdisk, page tables, zeroing pages) reports
 * progress every 64 KiB to 1 MiB; each report feeds the watchdog. */
static void boot_feed(enum boot_phase phase, uint32_t done, uint32_t total) {
    (void)phase;
    (void)done;
    (void)total;
    gta7lite_watchdog_feed();
}

void board_handoff(struct platform_devices *d, uintptr_t dtb_address, struct framebuffer *screen) {
    gta7lite_watchdog_feed();
    boot_progress_set_handler(boot_feed);
    const char *error =
        gta7lite_handoff(d, (uintptr_t)__image_start, (uintptr_t)__image_end, dtb_address);
    if (error) {
        if (d->has_framebuffer) {
            *screen = d->framebuffer;
            platform_set_framebuffer(screen);
        }
        panic(error);
    }
    if (!display_init(d, screen)) panic("display initialization failed");
    platform_set_framebuffer(screen);
}

void board_before_pages(const struct platform_devices *d) { (void)d; }

void board_pages_ready(struct platform_devices *d, struct framebuffer *screen) {
    (void)d;
    /* The USB link from here on, so that after a panic the tablet can be
     * restarted from the computer; the host sees it once the main loop
     * polls it (gta7lite_usb_connect). */
    page_host_usb_status(gta7lite_usb_init());
    usb_desktop_init(screen);
    page_host_render();
    display_poll();
    barrier();
}

bool board_processes_ready(const struct platform_devices *d, const struct framebuffer *screen) {
    /* Stop feeding the watchdog from page allocations once the main loop runs. */
    boot_progress_set_handler(0);
    /* Its firmware is a runtime file and its SPI a device mapping, both ready now. */
    page_host_touch_status(gta7lite_touch_init(d->lcm_name, screen->width, screen->height));
    gta7lite_usb_connect();
    return false;
}

/* A keyboard or mouse in the USB-C port: the port powers it and the
 * controller, lent by the fastboot link, is its host until it goes. Why it
 * does not work shows in the status lines. */
static const char *usb_start_error;

static void usb_device_poll(void) {
    enum gta7lite_typec_change change = gta7lite_typec_poll();
    if (change == GTA7LITE_TYPEC_GONE) {
        gta7lite_usb_host_stop();
        usb_start_error = 0;
    }
    if (change == GTA7LITE_TYPEC_SINK) usb_start_error = gta7lite_usb_host_start();
    gta7lite_usb_host_poll();
    const char *problem = gta7lite_typec_problem();
    if (!problem) problem = usb_start_error ? usb_start_error : gta7lite_usb_host_problem();
    page_host_usb_device_status(problem);
}

void board_poll(void) {
    gta7lite_watchdog_feed();
    gta7lite_usb_poll();
    usb_device_poll();
}

enum board_power board_power_poll(void) {
    return gta7lite_power_key_pressed() ? BOARD_POWER_PRESSED : BOARD_POWER_NONE;
}

void board_input(struct pointer_event *event) {
    struct touch_frame frame = {0};
    bool primary = gta7lite_touch_poll(event, page_host_touch_wanted() ? &frame : 0);
    page_host_touch(&frame, primary ? event : 0);
    usb_desktop_poll();
    volume_poll();
    gta7lite_cpu_clock_poll(process_user_us());
}

void board_after_frame(void) { }

void board_screen_standby(bool on, struct pointer_event *cancel) {
    usb_desktop_standby(on);
    if (on) {
        *cancel = (struct pointer_event){.cancelled = true};
        display_blank();
        gta7lite_touch_standby(true);
        gta7lite_display_standby(true);
        return;
    }
    gta7lite_display_standby(false);
    gta7lite_touch_standby(false);
}

void board_system_standby(bool on) {
    /* No USB device is powered in standby. */
    gta7lite_typec_standby(on);
    if (on) {
        gta7lite_usb_host_stop();
        usb_start_error = 0;
        (void)gta7lite_cpu_clock(false);
        arm_smp_sleep();
        wifi_setup_standby(true);
        wifi_device_standby(true);
        return;
    }
    arm_smp_wake();
    wifi_device_standby(false);
    wifi_setup_standby(false);
}

void board_standby_step(struct pointer_event *scratch) { (void)scratch; }

void board_standby_sleep(void) {
    arm_smp_standby_poll();
    cpu_sleep_us(BOARD_STANDBY_POLL_US);
}

static void panic_recovery(const char *message, uint32_t affinity, uint32_t frequency) {
    (void)message;
    /* LK leaves the watchdog running, and its reset would take the message.
     * On CPU 0 the USB link stays up, started now if it was not yet, and
     * taken back from a USB device's host: the computer can restart the
     * tablet, or flash a fixed system. */
    if (!affinity) gta7lite_usb_rescue();
    bool usb = !affinity && !gta7lite_usb_init();
    if (usb) {
        fastboot_panic();
        gta7lite_usb_connect();
    }
    for (;;) {
        gta7lite_watchdog_feed();
        if (usb) gta7lite_usb_poll();
        for (uint64_t at = arch_counter(); arch_counter() - at < frequency / 1000;) { }
    }
}

const struct board_drivers board_drivers = {
    .display_init = display_loader_framebuffer,
    .battery_read = gta7lite_battery_read, .battery_cell = &gta7lite_battery_cell,
    .download_available = gta7lite_download_mode_available, .download_mode = gta7lite_download_mode,
    .watchdog_feed = gta7lite_watchdog_feed, .panic_recovery = panic_recovery,
};
