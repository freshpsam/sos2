#include "display.h"
#include "cursor.h"
#include "platform.h"
#include "remote_desktop.h"
/* QEMU's display is virtio-gpu. The devices keep the framebuffer their loader
 * set up; the Nexus 5's panel shows it only as frames sent to it
 * (boards/nexus5/display.c). */
#ifndef SOS2_DEVICE
#define QEMU_DISPLAY 1
#endif
#ifdef SOS2_BOARD_NEXUS5
#include "nexus5.h"
#endif
#ifndef SOS2_BOARD_REDMI2
static struct framebuffer *screen;
#endif
#ifdef QEMU_DISPLAY
#include "virtio_gpu.h"
#endif
uint32_t display_screen_width(uint32_t width, uint32_t height) {
    if (!width || !height) {
        width = 16;
        height = 9;
    }
    uint64_t columns = DISPLAY_COLUMNS(width, height);
    return columns < USER_SURFACE_WIDTH_MIN   ? USER_SURFACE_WIDTH_MIN
           : columns > USER_SURFACE_WIDTH_MAX ? USER_SURFACE_WIDTH_MAX
                                              : (uint32_t)columns;
}

bool display_init(const struct platform_devices *devices, struct framebuffer *out) {
#ifdef SOS2_BOARD_REDMI2
    (void)devices;
    (void)out;
    return false; /* The phone uses its verified handoff. */
#elif defined(SOS2_LOADER_FRAMEBUFFER)
    /* The bootloader's framebuffer, from the verified handoff; no GPU. */
    screen = out;
    *out = devices->framebuffer;
    return devices->has_framebuffer;
#else
    /* The screen is the desktop itself, as wide as the virtio display's
     * window is shaped (RUN_ARGS='--screen'). */
    screen = out;
    return virtio_gpu_init(devices, out);
#endif
}

void display_poll(void) {
#ifdef SOS2_BOARD_NEXUS5
    nexus5_display_poll();
#elif defined(QEMU_DISPLAY)
    virtio_gpu_poll();
#endif
}

void display_flush_error(void) {
#ifdef SOS2_BOARD_NEXUS5
    /* Only the boot CPU sends frames; its waits read the timer. */
    if (!arch_cpu_affinity() && arch_counter_frequency()) nexus5_display_flush();
#elif defined(QEMU_DISPLAY)
    /* Only the boot CPU owns the queue. A broken timer must not recurse into
     * panic through the driver's timeout checks. */
    if (!screen || arch_cpu_affinity() || !arch_counter_frequency()) return;
    virtio_gpu_damage(0, 0, screen->width, screen->height);
    (void)virtio_gpu_sync();
#endif
}

void display_blank(void) {
#ifndef SOS2_BOARD_REDMI2
    /* Black in standby: QEMU has no backlight, and the tablet's panel wakes
     * showing it until the next full redraw restores the desktop and pages. */
    if (!screen) return;
    gfx_rect(screen, 0, 0, (int)gfx_width(screen), (int)gfx_height(screen), 0);
#ifdef SOS2_BOARD_NEXUS5
    nexus5_display_damage();
#endif
#ifdef QEMU_DISPLAY
    virtio_gpu_damage(0, 0, screen->width, screen->height);
#endif
#endif
}

/* A region drawn in bands and not yet shown (display_show_region). */
static bool bands_pending;

bool display_draw_region(struct framebuffer *visible, const struct framebuffer *source, unsigned x,
                         unsigned y, unsigned width, unsigned height) {
    /* A remote viewer is shown what the screen is. */
    remote_desktop_damage(source, x, y, width, height);
    /* A mouse's cursor, drawn over the screen, goes back over what each band
     * drew under it, before the pointer can move it off again. */
    if (!gfx_present_scaled_region(visible, source, x, y, width, height)) return false;
    bands_pending = true;
    cursor_presented(visible, source, x, y, width, height);
    return true;
}

void display_cursor_drawn(unsigned x0, unsigned y0, unsigned x1, unsigned y1) {
    (void)x0;
    (void)y0;
    (void)x1;
    (void)y1;
#ifdef SOS2_BOARD_NEXUS5
    /* Sent now, unless a region drawn in bands waits to be shown whole: its
     * show sends the cursor too. */
    if (!bands_pending) nexus5_display_damage();
#endif
}

void display_show_region(struct framebuffer *visible, const struct framebuffer *source, unsigned x,
                         unsigned y, unsigned width, unsigned height) {
    bands_pending = false;
#if defined(SOS2_BOARD_NEXUS5) || !defined(QEMU_DISPLAY)
    (void)source;
    (void)x;
    (void)y;
    (void)width;
    (void)height;
#endif
#ifdef SOS2_BOARD_NEXUS5
    if (visible == screen) nexus5_display_damage();
#elif !defined(QEMU_DISPLAY)
    (void)visible;
#endif
#ifdef QEMU_DISPLAY
    if (visible == screen && width && height && x < source->width && y < source->height) {
        if (width > source->width - x) width = source->width - x;
        if (height > source->height - y) height = source->height - y;
        unsigned x0 = ((uint64_t)x * visible->width + source->width - 1) / source->width;
        unsigned y0 = ((uint64_t)y * visible->height + source->height - 1) / source->height;
        unsigned x1 = ((uint64_t)(x + width) * visible->width + source->width - 1) / source->width;
        unsigned y1 =
            ((uint64_t)(y + height) * visible->height + source->height - 1) / source->height;
        virtio_gpu_damage(x0, y0, x1 - x0, y1 - y0);
    }
#endif
}

bool display_present_region(struct framebuffer *visible, const struct framebuffer *source,
                            unsigned x, unsigned y, unsigned width, unsigned height) {
    if (!display_draw_region(visible, source, x, y, width, height)) return false;
    display_show_region(visible, source, x, y, width, height);
    return true;
}

bool display_present(struct framebuffer *visible, const struct framebuffer *source) {
    return source && display_present_region(visible, source, 0, 0, source->width, source->height);
}
