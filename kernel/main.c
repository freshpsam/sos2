#include "platform.h"
#include "desktop/display.h"
#include "boot/arm_trial.h"
#include "board.h"
#include "process/process.h"
#include "desktop/page_host.h"
#include "desktop/battery.h"
#include "desktop/haptics.h"
#include "machine.h"
static struct framebuffer screen;

static boot_progress_handler progress;
static enum boot_phase phase;
static uint32_t completed, total;

void boot_progress_set_handler(boot_progress_handler next) { progress = next; }

void boot_progress_report(enum boot_phase next, uint32_t done, uint32_t size) {
    phase = next;
    total = size;
    completed = done > size ? size : done;
    boot_progress_poll();
}

void boot_progress_poll(void) {
    if (progress) progress(phase, completed, total);
}

/* Standby: a power-button tap turns the screen off, cancels input, hides and
 * freezes pages, and lets CPU 0 sleep between polls of the power key,
 * network and service worker; the next tap wakes the system with a full
 * redraw. What each board turns off and how deep it sleeps is its own
 * (board.h): on the Redmi 2, for one, the backlight, then the panel,
 * held in reset, and the touch controller go to sleep, Wi-Fi saves power in
 * its firmware, an idle GPU stops its clocks, the idle secondary CPUs and
 * then CPU 0 power down, the CPU cluster runs at 200 MHz and, once Wi-Fi's
 * radio is off and the power key's interrupt is armed, the whole chip sleeps
 * 10 s at a time (boards/redmi2/kernel_board.c); QEMU's screen goes black.
 * The battery gauge is not read meanwhile. */
static bool standby;

static void enter_standby(struct pointer_event *cancel) {
    standby = true;
    haptics_stop();
    page_host_screen_active(false);
    board_screen_standby(true, cancel);
    page_host_input(cancel);
    process_freeze(true);
    battery_standby(true);
    if (board_drivers.system_standby) board_drivers.system_standby(true);
}

static void leave_standby(void) {
    standby = false;
    if (board_drivers.system_standby) board_drivers.system_standby(false);
    battery_standby(false);
    process_freeze(false);
    page_host_screen_active(true);
    board_screen_standby(false, 0);
    page_host_redraw();
}

void kernel_main(const void *boot) {
    static struct platform_devices devices;
    if (!machine_discover(boot, &devices)) panic("invalid boot information");
    devices.kernel = (struct memory_region){(uintptr_t)__image_start,
                                            (uintptr_t)(__image_end - __image_start)};
    const char *error = board_handoff(&devices);
#ifdef ARM_TRIALS
    if (!error) system_update_trial_boot(&devices);
#endif
    /* An error too shows on a loader's framebuffer that passed its checks. */
    if ((!error || devices.framebuffer_size) && display_init(&devices, &screen))
        platform_set_framebuffer(&screen);
    if (error) panic(error);
    if (!gfx_framebuffer_valid(&screen)) panic("display initialization failed");
    if (board_drivers.before_pages) board_drivers.before_pages(&devices, &screen);
    page_host_init(&screen, devices.bootargs);
    board_pages_ready(&devices, &screen);
    haptics_init(); /* On the phone, through the power driver's PMIC access. */
    if (!process_init(&devices)) panic("protected process initialization failed");
    struct pointer_event event;
    if (board_processes_ready(&devices, &screen)) enter_standby(&event);
    for (;;) {
        loop_time_update();
        if (board_drivers.poll) board_drivers.poll();
        (void)haptics_poll();
        enum board_power power = board_power_poll();
        if (power == BOARD_POWER_SCREEN_OFF || (power == BOARD_POWER_PRESSED && !standby))
            enter_standby(&event);
        else if (power == BOARD_POWER_SCREEN_ON || (power == BOARD_POWER_PRESSED && standby))
            leave_standby();
        if (standby) {
            process_step();
            display_poll();
            if (board_drivers.standby_sleep) board_drivers.standby_sleep();
            else cpu_sleep_us(BOARD_STANDBY_POLL_US);
            continue;
        }
        process_turnaround();
        board_input(&event);
        page_host_render();
        process_turnaround();
        display_poll();
        if (board_drivers.after_frame) board_drivers.after_frame();
        /* A tap's buzz ends here, not after process_step, whose service
         * worker can hold CPU 0 for tens of ms; meanwhile the display keeps
         * publishing the press. */
        while (haptics_poll()) display_poll();
        arch_yield();
        process_step();
        /* Check polled input at least twice a frame. The scheduler also
         * observes earlier thread deadlines and the network's next poll. */
        uint32_t idle = page_host_frame_pending() ? 0 : process_idle_us(8000);
        if (idle) cpu_sleep_us(idle);
    }
}
