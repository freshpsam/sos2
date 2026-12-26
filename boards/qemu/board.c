#include "board.h"
#include "boot/memory.h"
#include "qemu.h"
#include "platform.h"
#include "desktop/display.h"
#include "desktop/keyboard.h"
#include "desktop/page_host.h"
#include "machine.h"

/* QEMU's machines' part of the kernel's start and main loop (kernel/main.c):
 * the loader's kernel and device tree checked, virtio's display, tablet,
 * keyboard and power key (a PL061 GPIO). Its standby only turns the screen
 * black. */
const char *board_handoff(struct platform_devices *d) { return boot_handoff_memory(d); }

/* QEMU virt's power button: its gpio-key holds a PL061 input high for about
 * 100 ms per press (QMP system_powerdown, or Machine > Power Down in a QEMU
 * window). The pin is only read, never driven or configured.
 * https://developer.arm.com/documentation/ddi0190/b (PL061 TRM, 3.3.1 GPIODATA)
 * https://gitlab.com/qemu-project/qemu/-/blob/master/hw/gpio/gpio_key.c */
enum { POWER_SAMPLE_US = 10000, POWER_DEBOUNCE_US = 20000 };

static uintptr_t power_data;
static bool power_candidate, power_stable;
static uint64_t power_sampled, power_since;

static void power_key_init(uintptr_t gpio, unsigned pin) {
    /* PrimeCell peripheral IDs 0..1 (PL061) and component IDs. */
    static const uint8_t id[6] = {0x61, 0x10, 0x0d, 0xf0, 0x05, 0xb1};
    static const uint16_t offset[6] = {0xfe0, 0xfe4, 0xff0, 0xff4, 0xff8, 0xffc};
    for (unsigned i = 0; i < 6; ++i)
        if ((mmio_read32(gpio + offset[i]) & 0xff) != id[i]) return;
    /* GPIODATA reads only the pins selected by address bits [9:2]. A key held
     * during boot must be released before a press counts. */
    power_data = gpio + (4u << pin);
    power_candidate = power_stable = mmio_read32(power_data) != 0;
    power_sampled = power_since = time_us();
}

static bool power_key_pressed(void) {
    if (!power_data) return false;
    uint64_t now = time_us();
    if (now - power_sampled < POWER_SAMPLE_US) return false;
    power_sampled = now;
    bool pressed = mmio_read32(power_data) != 0;
    if (pressed != power_candidate) {
        power_candidate = pressed;
        power_since = now;
        return false;
    }
    if (now - power_since < POWER_DEBOUNCE_US || pressed == power_stable) return false;
    power_stable = pressed;
    return pressed;
}

void board_network_init(const struct platform_devices *d, struct net_device *out) {
    qemu_net_init(d, out);
}

void board_pages_ready(struct platform_devices *d, struct framebuffer *screen) {
    page_host_render();
    display_poll();
    barrier();
    if (!qemu_input_init(d, screen->width, screen->height)) panic("input initialization failed");
    if (d->power_key_gpio) power_key_init(d->power_key_gpio, d->power_key_pin);
}

bool board_processes_ready(const struct platform_devices *, const struct framebuffer *) {
    return false;
}

enum board_power board_power_poll(void) {
    return power_key_pressed() ? BOARD_POWER_PRESSED : BOARD_POWER_NONE;
}

void board_input(struct pointer_event *event) {
    /* Drain queued virtio tablet reports. Taking one per pass lets the
     * 64-event ring fill while the loop is slow, and the device then drops
     * whole reports, including button releases. page_host merges pure
     * motion. */
    for (unsigned budget = 0; budget < 16; ++budget) {
        int32_t wheel_x = 0, wheel_y = 0;
        if (!qemu_pointer_poll(event, &wheel_x, &wheel_y)) break;
        page_host_input(event);
        page_host_wheel(event, wheel_x, wheel_y);
        if (event->cancelled) break;
    }
    /* Dispatch pointer releases before keyboard events in the same poll. */
    struct user_event key;
    qemu_keyboard_poll();
    for (unsigned budget = 0; budget < 32 && keyboard_poll(&key); ++budget)
        page_host_keyboard(&key);
}

void board_screen_standby(bool on, struct pointer_event *cancel) {
    if (!on) return;
    *cancel = (struct pointer_event){.cancelled = true};
    display_blank();
}

static void standby_sleep(void) {
    /* Drop input queued while the screen is off; nothing acts on it. */
    struct pointer_event scratch;
    int32_t wheel_x, wheel_y;
    struct user_event key;
    for (unsigned budget = 0; budget < 16 && qemu_pointer_poll(&scratch, &wheel_x, &wheel_y);
         ++budget) { }
    qemu_keyboard_poll();
    for (unsigned budget = 0; budget < 32 && keyboard_poll(&key); ++budget) { }
    cpu_sleep_us(BOARD_STANDBY_POLL_US);
}

const struct board_drivers board_drivers = {
    .display_init = qemu_display_init, .display_poll = qemu_display_poll,
    .region_damaged = qemu_display_damage, .display_flush = qemu_display_sync,
    .standby_sleep = standby_sleep,
};
