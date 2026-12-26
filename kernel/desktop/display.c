#include "display.h"
#include "boot/arguments.h"
#include "cursor.h"
#include "platform.h"
#include "remote/desktop.h"
#include "board.h"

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

bool display_init(const struct platform_devices *devices, struct framebuffer *out) {
    screen = out;
    if (board_drivers.display_init) return board_drivers.display_init(devices, out);
    *out = devices->framebuffer;
    return devices->framebuffer_size != 0;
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

/* A rectangle of the screen in drawing coordinates, which are a panel's own
 * unless it is turned; only QEMU's display takes regions, and it never is. */
struct area {
    unsigned x0, y0, x1, y1;
};

static void damaged(struct area a) {
    if (board_drivers.frame_damaged) board_drivers.frame_damaged();
    if (board_drivers.region_damaged && a.x1 > a.x0 && a.y1 > a.y0)
        board_drivers.region_damaged(a.x0, a.y0, a.x1 - a.x0, a.y1 - a.y0);
}

void display_blank(void) {
    unsigned width = gfx_width(screen), height = gfx_height(screen);
    gfx_rect(screen, 0, 0, (int)width, (int)height, 0);
    damaged((struct area){0, 0, width, height});
}

/* A region drawn in bands and not yet shown (display_show_region). */
static bool bands_pending;

void display_cursor_drawn(unsigned x0, unsigned y0, unsigned x1, unsigned y1) {
    if (!bands_pending) damaged((struct area){x0, y0, x1, y1});
}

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

/* Where the scaler puts a region of source's pixels on the screen's rows from
 * top on, rounded as it rounds (kernel/desktop/graphics.c). */
static struct area scaled(const struct framebuffer *source, unsigned top, unsigned x, unsigned y,
                          unsigned width, unsigned height) {
    if (x >= source->width || y >= source->height) return (struct area){0};
    if (width > source->width - x) width = source->width - x;
    if (height > source->height - y) height = source->height - y;
    unsigned w = gfx_width(screen), h = gfx_height(screen) - top;
    return (struct area){gfx_scaled_edge(x, w, source->width),
                         top + gfx_scaled_edge(y, h, source->height),
                         gfx_scaled_edge(x + width, w, source->width),
                         top + gfx_scaled_edge(y + height, h, source->height)};
}

/* A region of source, whose rows begin at start and wrap, scaled onto the
 * screen's rows from top on: on a turned panel, whose drawn row y is its
 * column width - 1 - y, the first columns of every row. */
static void draw(const struct framebuffer *source, unsigned top, unsigned start, unsigned x,
                 unsigned y, unsigned width, unsigned height) {
    struct framebuffer rows = *screen;
    if (rows.turned) rows.width -= top;
    else {
        rows.pixels = (unsigned char *)rows.pixels + (size_t)top * rows.stride;
        rows.height -= top;
    }
    if (!gfx_present_scaled(&rows, source, start, x, y, width, height)) return;
    bands_pending = true;
    /* A mouse's cursor, drawn over the screen, goes back over what each band
     * drew under it, before the pointer can move it off again. */
    struct area a = scaled(source, top, x, y, width, height);
    cursor_redrawn(a.x0, a.y0, a.x1, a.y1);
}

void display_draw_region(const struct framebuffer *source, unsigned x, unsigned y, unsigned width,
                         unsigned height) {
    source_pixels(source, &x, &y, &width, &height);
    /* A remote viewer is shown what the screen is. */
    remote_desktop_damage(source, x, y, width, height);
    draw(source, 0, 0, x, y, width, height);
}

void display_show_region(const struct framebuffer *source, unsigned x, unsigned y, unsigned width,
                         unsigned height) {
    bands_pending = false;
    source_pixels(source, &x, &y, &width, &height);
    damaged(scaled(source, 0, x, y, width, height));
}

/* The screen's first row below the desktop's row SURFACE_TOP. */
static unsigned page_top(void) {
    return gfx_scaled_edge(SURFACE_TOP, gfx_height(screen), SCREEN_HEIGHT);
}

void display_draw_page(const struct framebuffer *page, unsigned start, unsigned x, unsigned y,
                       unsigned width, unsigned height) {
    draw(page, page_top(), start, x, y, width, height);
}

void display_show_page(const struct framebuffer *page, unsigned x, unsigned y, unsigned width,
                       unsigned height) {
    bands_pending = false;
    damaged(scaled(page, page_top(), x, y, width, height));
}

void display_present_region(const struct framebuffer *source, unsigned x, unsigned y,
                            unsigned width, unsigned height) {
    display_draw_region(source, x, y, width, height);
    display_show_region(source, x, y, width, height);
}
