#include "display.h"
#include "cursor.h"
#include "platform.h"
#include "remote_desktop.h"
#include "board_drivers.h"

static struct framebuffer *screen;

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

bool display_loader_framebuffer(const struct platform_devices *devices, struct framebuffer *out) {
    *out = devices->framebuffer;
    return devices->has_framebuffer;
}

bool display_init(const struct platform_devices *devices, struct framebuffer *out) {
    if (!board_drivers.display_init) return false;
    screen = out;
    return board_drivers.display_init(devices, out);
}

void display_poll(void) {
    if (board_drivers.display_poll) board_drivers.display_poll();
}

void display_flush_error(void) {
    /* Only the boot CPU owns the display. The driver's waits need a working timer. */
    if (!board_drivers.display_flush || arch_cpu_affinity() || !arch_counter_frequency()) return;
    if (board_drivers.region_damaged) {
        if (!screen) return;
        board_drivers.region_damaged(0, 0, screen->width, screen->height);
    }
    board_drivers.display_flush();
}

void display_blank(void) {
    if (!screen) return;
    gfx_rect(screen, 0, 0, (int)gfx_width(screen), (int)gfx_height(screen), 0);
    if (board_drivers.frame_damaged) board_drivers.frame_damaged();
    if (board_drivers.region_damaged) board_drivers.region_damaged(0, 0, screen->width, screen->height);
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
    if (!bands_pending && board_drivers.frame_damaged) board_drivers.frame_damaged();
}

void display_show_region(struct framebuffer *visible, const struct framebuffer *source, unsigned x,
                         unsigned y, unsigned width, unsigned height) {
    bands_pending = false;
    if (visible != screen) return;
    if (board_drivers.frame_damaged) board_drivers.frame_damaged();
    if (board_drivers.region_damaged && width && height && x < source->width && y < source->height) {
        if (width > source->width - x) width = source->width - x;
        if (height > source->height - y) height = source->height - y;
        unsigned x0 = ((uint64_t)x * visible->width + source->width - 1) / source->width;
        unsigned y0 = ((uint64_t)y * visible->height + source->height - 1) / source->height;
        unsigned x1 = ((uint64_t)(x + width) * visible->width + source->width - 1) / source->width;
        unsigned y1 =
            ((uint64_t)(y + height) * visible->height + source->height - 1) / source->height;
        board_drivers.region_damaged(x0, y0, x1 - x0, y1 - y0);
    }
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
