#include "kernel_board.h"
#include "board_drivers.h"
#include "net_device.h"
#include "wifi_setup.h"
#include "platform.h"
#include "display.h"
#include "machine.h"
#include "page_host.h"
#include "pc.h"
#include "cursor.h"

/* A PC's part of the kernel's start and main loop (kernel/main.c): the
 * screen is the GOP framebuffer SOS2's UEFI loader handed over (x64) or
 * v86's Bochs display (x86, arch/x64/machine.c), the whole monitor the
 * desktop, as wide as its shape makes it (display_screen_width), but for
 * black bars on a monitor squarer than 4:3 or wider than 2.4:1, and panics
 * on the whole monitor. PCI's devices are found at the handoff, so that the
 * kernel maps their windows, and the devices beside it start once it has
 * (pc.h): keyboards type and mice act as a finger, with a cursor drawn over
 * the desktop. ACPI's power button toggles standby, which only turns the
 * desktop black: GOP has no way to turn a monitor off. */
extern char __image_start[], __image_end[];

static struct framebuffer monitor;
static uint32_t desktop_left, desktop_top, desktop_width, desktop_height;

void board_handoff(struct platform_devices *d, uintptr_t dtb_address, struct framebuffer *screen) {
    (void)dtb_address;
    uintptr_t start = (uintptr_t)__image_start, end = (uintptr_t)__image_end;
    if (end <= start || !fdt_range_in_ram(d, start, end - start))
        panic("kernel static memory outside RAM");
    if (!d->has_framebuffer || !display_init(d, screen)) panic("display initialization failed");
    monitor = *screen;
    platform_set_framebuffer(&monitor);
    desktop_width = monitor.width;
    desktop_height = monitor.height;
    if ((uint64_t)monitor.width * SCREEN_HEIGHT < (uint64_t)monitor.height * USER_SURFACE_WIDTH_MIN)
        desktop_height =
            (uint32_t)((uint64_t)monitor.width * SCREEN_HEIGHT / USER_SURFACE_WIDTH_MIN);
    else if ((uint64_t)monitor.width * SCREEN_HEIGHT >
             (uint64_t)monitor.height * USER_SURFACE_WIDTH_MAX)
        desktop_width =
            (uint32_t)((uint64_t)monitor.height * USER_SURFACE_WIDTH_MAX / SCREEN_HEIGHT);
    desktop_left = (monitor.width - desktop_width) / 2;
    desktop_top = (monitor.height - desktop_height) / 2;
    gfx_rect(&monitor, 0, 0, (int)monitor.width, (int)monitor.height, 0);
    screen->pixels = (unsigned char *)monitor.pixels + (size_t)desktop_top * monitor.stride +
                     (size_t)desktop_left * 4;
    screen->width = desktop_width;
    screen->height = desktop_height;
    /* Set the pointer bounds before network_init starts xHCI. Reports can
     * arrive while the remaining USB devices are still being enumerated. */
    usb_input_screen(monitor.width, monitor.height, desktop_left, desktop_top, desktop_width,
                     desktop_height);
    cursor_init(screen, 1, 1);
    pci_scan(d);
    pc_devices_handoff(d, &monitor);
}

void board_network_init(const struct platform_devices *d, struct net_device *out) {
    wifi_setup_init(0, 0);
    (void)pc_network_init(d, out);
}

void board_before_pages(const struct platform_devices *d) { (void)d; }

void board_pages_ready(struct platform_devices *d, struct framebuffer *screen) {
    (void)d;
    (void)screen;
    page_host_render();
    display_poll();
}

bool board_processes_ready(const struct platform_devices *d, const struct framebuffer *screen) {
    (void)screen;
    acpi_power_start(d);
    pc_devices_start(d);
    return false;
}

void board_poll(void) { pc_devices_poll(); }

enum board_power board_power_poll(void) {
    return acpi_power_pressed() ? BOARD_POWER_PRESSED : BOARD_POWER_NONE;
}

void board_input(struct pointer_event *event) {
    struct usb_pointer p;
    for (unsigned budget = 0; budget < 16 && usb_pointer_poll(&p); ++budget) {
        cursor_show((uint32_t)p.x - desktop_left, (uint32_t)p.y - desktop_top);
        *event = (struct pointer_event){(uint32_t)p.x - desktop_left, (uint32_t)p.y - desktop_top,
                                        p.down, false};
        page_host_input(event);
        if (p.wheel) page_host_wheel(event, 0, p.wheel);
    }
    struct user_event key;
    for (unsigned budget = 0; budget < 32 && usb_keyboard_poll(&key); ++budget)
        page_host_keyboard(&key);
}

void board_after_frame(void) { }

void board_screen_standby(bool on, struct pointer_event *cancel) {
    if (!on) return;
    *cancel = (struct pointer_event){.cancelled = true};
    cursor_hide();
    display_blank();
}

void board_system_standby(bool on) { (void)on; }

/* Input while the screen is off acts on nothing. */
void board_standby_step(struct pointer_event *scratch) {
    (void)scratch;
    struct usb_pointer p;
    struct user_event key;
    for (unsigned budget = 0; budget < 16 && usb_pointer_poll(&p); ++budget) { }
    for (unsigned budget = 0; budget < 32 && usb_keyboard_poll(&key); ++budget) { }
}

void board_standby_sleep(void) { cpu_sleep_us(BOARD_STANDBY_POLL_US); }

/* An x64 PC may have no one at it: a panic restarts it (pc_log.c), and
 * so does its watchdog (tco.c) when CPU 0's loop stops. */
const struct board_drivers board_drivers = {
    .display_init = display_loader_framebuffer,
#ifdef __x86_64__
    .watchdog_feed = tco_feed,
    .panic_recovery = pc_panic_recovery,
#endif
};
