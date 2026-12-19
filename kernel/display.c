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
    uint32_t columns = gfx_layout_columns(width, height, SCREEN_HEIGHT);
    return columns < USER_SURFACE_WIDTH_MIN   ? USER_SURFACE_WIDTH_MIN
           : columns > USER_SURFACE_WIDTH_MAX ? USER_SURFACE_WIDTH_MAX
                                              : columns;
}

uint32_t display_scale(const char *args) {
    char text[16];
    if (!boot_argument_copy(args, "sos2.scale=", text, sizeof(text))) return DISPLAY_SCALE_NATIVE;
    if (!strcmp(text, "native")) return DISPLAY_SCALE_NATIVE;
    uint32_t thousandths = 0;
    unsigned places = 0;
    bool point = false, digits = false;
    for (const char *c = text; *c; ++c) {
        if (*c == '.' && !point) point = true;
        else if (*c < '0' || *c > '9' || thousandths > 100000)
            panic("invalid sos2.scale boot argument");
        else if (!point || places < 3) {
            thousandths = thousandths * 10 + (uint32_t)(*c - '0');
            places += point;
            digits = true;
        }
    }
    if (!digits) panic("invalid sos2.scale boot argument");
    for (; places < 3; ++places) thousandths *= 10;
    return thousandths;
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

/* A region of the source's drawing coordinates (struct framebuffer's columns
 * and rows) as its pixels, which its drawing fills (gfx_pixel_x): clipped to
 * the source, empty past it. */
static void source_pixels(const struct framebuffer *source, unsigned *x, unsigned *y,
                          unsigned *width, unsigned *height) {
    unsigned columns = gfx_columns(source), rows = gfx_rows(source);
    if (*x > columns) *x = columns;
    if (*y > rows) *y = rows;
    if (*width > columns - *x) *width = columns - *x;
    if (*height > rows - *y) *height = rows - *y;
    unsigned x1 = gfx_pixel_x(source, *x + *width), y1 = gfx_pixel_y(source, *y + *height);
    *x = gfx_pixel_x(source, *x);
    *y = gfx_pixel_y(source, *y);
    *width = x1 - *x;
    *height = y1 - *y;
}

bool display_draw_region(struct framebuffer *visible, const struct framebuffer *source, unsigned x,
                         unsigned y, unsigned width, unsigned height) {
    source_pixels(source, &x, &y, &width, &height);
    /* A remote viewer is shown what the screen is. */
    remote_desktop_damage(source, x, y, width, height);
    /* A mouse's cursor, drawn over the screen, goes back over what each band
     * drew under it, before the pointer can move it off again. */
    if (!gfx_present_scaled_region(visible, source, 0, x, y, width, height)) return false;
    bands_pending = true;
    cursor_presented(visible, source, x, y, width, height);
    return true;
}

void display_cursor_drawn(unsigned x0, unsigned y0, unsigned x1, unsigned y1) {
    if (bands_pending) return;
    if (board_drivers.frame_damaged) board_drivers.frame_damaged();
    if (board_drivers.region_damaged && x1 > x0 && y1 > y0)
        board_drivers.region_damaged(x0, y0, x1 - x0, y1 - y0);
}

void display_show_region(struct framebuffer *visible, const struct framebuffer *source, unsigned x,
                         unsigned y, unsigned width, unsigned height) {
    bands_pending = false;
    if (visible != screen) return;
    if (board_drivers.frame_damaged) board_drivers.frame_damaged();
    source_pixels(source, &x, &y, &width, &height);
    if (board_drivers.region_damaged && width && height) {
        unsigned x0 = gfx_scaled_edge(x, visible->width, source->width),
                 y0 = gfx_scaled_edge(y, visible->height, source->height),
                 x1 = gfx_scaled_edge(x + width, visible->width, source->width),
                 y1 = gfx_scaled_edge(y + height, visible->height, source->height);
        board_drivers.region_damaged(x0, y0, x1 - x0, y1 - y0);
    }
}

/* The screen's first row below the desktop's row SURFACE_TOP, rounded as the
 * scaler rounds (kernel/graphics.c). */
static unsigned page_top(const struct framebuffer *visible) {
    return gfx_scaled_edge(SURFACE_TOP, gfx_height(visible), SCREEN_HEIGHT);
}

/* The page area as a framebuffer of its own: on a turned panel, whose drawn
 * row y is its column width - 1 - y, the first columns of every row. */
static struct framebuffer page_area(const struct framebuffer *visible) {
    struct framebuffer area = *visible;
    unsigned top = page_top(visible);
    if (visible->turned) area.width -= top;
    else {
        area.pixels = (unsigned char *)area.pixels + (size_t)top * area.stride;
        area.height -= top;
    }
    return area;
}

/* The page's region in drawing coordinates, rounded as the scaler rounds. */
static bool page_region(const struct framebuffer *visible, const struct framebuffer *page,
                        unsigned x, unsigned y, unsigned width, unsigned height, unsigned *x0,
                        unsigned *y0, unsigned *x1, unsigned *y1) {
    if (!width || !height || x >= page->width || y >= page->height) return false;
    if (width > page->width - x) width = page->width - x;
    if (height > page->height - y) height = page->height - y;
    unsigned top = page_top(visible), aw = gfx_width(visible), ah = gfx_height(visible) - top;
    *x0 = gfx_scaled_edge(x, aw, page->width);
    *x1 = gfx_scaled_edge(x + width, aw, page->width);
    *y0 = top + gfx_scaled_edge(y, ah, page->height);
    *y1 = top + gfx_scaled_edge(y + height, ah, page->height);
    return *x1 > *x0 && *y1 > *y0;
}

bool display_draw_page(struct framebuffer *visible, const struct framebuffer *page,
                       unsigned start, unsigned x, unsigned y, unsigned width, unsigned height) {
    struct framebuffer area = page_area(visible);
    if (!gfx_present_scaled_region(&area, page, start, x, y, width, height)) return false;
    bands_pending = true;
    unsigned x0, y0, x1, y1;
    if (visible == screen && page_region(visible, page, x, y, width, height, &x0, &y0, &x1, &y1))
        cursor_redrawn(x0, y0, x1, y1);
    return true;
}

void display_show_page(struct framebuffer *visible, const struct framebuffer *page, unsigned x,
                       unsigned y, unsigned width, unsigned height) {
    bands_pending = false;
    if (visible != screen) return;
    if (board_drivers.frame_damaged) board_drivers.frame_damaged();
    unsigned x0, y0, x1, y1;
    /* Only QEMU's display takes regions, and it is never turned. */
    if (board_drivers.region_damaged && !visible->turned &&
        page_region(visible, page, x, y, width, height, &x0, &y0, &x1, &y1))
        board_drivers.region_damaged(x0, y0, x1 - x0, y1 - y0);
}

bool display_present_region(struct framebuffer *visible, const struct framebuffer *source,
                            unsigned x, unsigned y, unsigned width, unsigned height) {
    if (!display_draw_region(visible, source, x, y, width, height)) return false;
    display_show_region(visible, source, x, y, width, height);
    return true;
}

bool display_present(struct framebuffer *visible, const struct framebuffer *source) {
    return source &&
           display_present_region(visible, source, 0, 0, gfx_columns(source), gfx_rows(source));
}
