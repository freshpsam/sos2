#include "cursor.h"
#include "display.h"
#include "platform.h"

/* The cursor (include/cursor.h): an arrow whose tip is the pointer, black
 * edged white, drawn on the screen over what it covers, which is kept as
 * stored to put back. A phone's or the tablet's panel shows it as large as
 * the desktop's other pixels are shown, the arrow sampled to that size. It
 * has what it drew shown (display_cursor_drawn: the Nexus 5's panel takes
 * frames sent to it). */
#define SHAPE_WIDTH  12
#define SHAPE_HEIGHT 19
#define MOST_WIDTH   32
#define MOST_HEIGHT  48

static const char shape[SHAPE_HEIGHT][SHAPE_WIDTH + 1] = {
    "X           ", "XX          ", "X.X         ", "X..X        ", "X...X       ",
    "X....X      ", "X.....X     ", "X......X    ", "X.......X   ", "X........X  ",
    "X.........X ", "X......XXXXX", "X...X..X    ", "X..XX..X    ", "X.X  X..X   ",
    "XX   X..X   ", "X     X..X  ", "      X..X  ", "       XX   "};

static struct framebuffer *screen;
static unsigned width = SHAPE_WIDTH, height = SHAPE_HEIGHT, bytes;
/* The arrow at its size: 0 clear, 1 black, 2 white. */
static uint8_t arrow[MOST_HEIGHT][MOST_WIDTH];
/* What the drawn arrow covers, each pixel's bytes as stored. */
static uint32_t under[MOST_HEIGHT][MOST_WIDTH];
/* The drawn arrow's tip. */
static uint32_t at_x, at_y;
static bool shown;

void cursor_init(struct framebuffer *fb, unsigned scale_num, unsigned scale_den) {
    shown = false;
    screen = 0;
    if (!fb || !gfx_framebuffer_valid(fb) || !scale_num || !scale_den) return;
    bytes = fb->format == PIXEL_RGB565 ? 2 : fb->format == PIXEL_RGB888 ? 3 : 4;
    width = (SHAPE_WIDTH * scale_num + scale_den - 1) / scale_den;
    height = (SHAPE_HEIGHT * scale_num + scale_den - 1) / scale_den;
    if (width > MOST_WIDTH) width = MOST_WIDTH;
    if (height > MOST_HEIGHT) height = MOST_HEIGHT;
    if (width < SHAPE_WIDTH) width = SHAPE_WIDTH;
    if (height < SHAPE_HEIGHT) height = SHAPE_HEIGHT;
    for (unsigned y = 0; y < height; ++y)
        for (unsigned x = 0; x < width; ++x) {
            char c = shape[y * SHAPE_HEIGHT / height][x * SHAPE_WIDTH / width];
            arrow[y][x] = c == 'X' ? 1 : c == '.' ? 2 : 0;
        }
    screen = fb;
}

/* Drawn (x, y) as stored: row x at column width - 1 - y on a turned panel. */
static unsigned char *pixel(uint32_t x, uint32_t y) {
    uint32_t row = screen->turned ? x : y, column = screen->turned ? screen->width - 1 - y : x;
    return (unsigned char *)screen->pixels + (size_t)row * screen->stride + (size_t)column * bytes;
}

static uint32_t load(const unsigned char *p) {
    if (bytes == 4) return *(const volatile uint32_t *)p;
    if (bytes == 2) return *(const volatile uint16_t *)p;
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16;
}

static void store(unsigned char *p, uint32_t value) {
    if (bytes == 4) *(volatile uint32_t *)p = value;
    else if (bytes == 2) *(volatile uint16_t *)p = (uint16_t)value;
    else {
        p[0] = (uint8_t)value;
        p[1] = (uint8_t)(value >> 8);
        p[2] = (uint8_t)(value >> 16);
    }
}

/* Black or white as the screen stores it. */
static uint32_t ink(bool white) {
    if (screen->format == PIXEL_RGB565) return white ? 0xffff : 0;
    if (screen->format == PIXEL_ARGB8888) return white ? 0xffffffff : 0xff000000;
    return white ? 0xffffff : 0;
}

/* The arrow's pixels on the screen, [at_x, x1) x [at_y, y1). */
static void span(uint32_t *x1, uint32_t *y1) {
    uint32_t w = gfx_width(screen), h = gfx_height(screen);
    *x1 = at_x + width < w ? at_x + width : w;
    *y1 = at_y + height < h ? at_y + height : h;
}

static void draw(void) {
    uint32_t x1, y1;
    span(&x1, &y1);
    uint32_t black = ink(false), white = ink(true);
    for (uint32_t y = at_y; y < y1; ++y)
        for (uint32_t x = at_x; x < x1; ++x) {
            uint8_t a = arrow[y - at_y][x - at_x];
            if (a) store(pixel(x, y), a == 1 ? black : white);
        }
}

static void keep(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) {
    for (uint32_t y = y0; y < y1; ++y)
        for (uint32_t x = x0; x < x1; ++x) under[y - at_y][x - at_x] = load(pixel(x, y));
}

static void erase(void) {
    uint32_t x1, y1;
    span(&x1, &y1);
    for (uint32_t y = at_y; y < y1; ++y)
        for (uint32_t x = at_x; x < x1; ++x)
            if (arrow[y - at_y][x - at_x]) store(pixel(x, y), under[y - at_y][x - at_x]);
    shown = false;
    display_cursor_drawn(at_x, at_y, x1, y1);
}

/* The arrow drawn with its tip at (x, y), the old one put away first. */
static void apply(uint32_t x, uint32_t y) {
    if (shown) erase();
    uint32_t w = gfx_width(screen), h = gfx_height(screen);
    at_x = x < w ? x : w - 1;
    at_y = y < h ? y : h - 1;
    uint32_t x1, y1;
    span(&x1, &y1);
    keep(at_x, at_y, x1, y1);
    draw();
    shown = true;
    display_cursor_drawn(at_x, at_y, x1, y1);
}

void cursor_show(uint32_t x, uint32_t y) {
    if (screen && (!shown || at_x != x || at_y != y)) apply(x, y);
}

void cursor_hide(void) {
    if (screen && shown) erase();
}

void cursor_redrawn(unsigned x0, unsigned y0, unsigned x1, unsigned y1) {
    if (!screen) return;
    if (shown) {
        /* The part of the arrow drawn over: what is there now is kept. */
        uint32_t right, bottom;
        span(&right, &bottom);
        if (x0 < at_x) x0 = at_x;
        if (y0 < at_y) y0 = at_y;
        if (x1 > right) x1 = right;
        if (y1 > bottom) y1 = bottom;
        if (x0 < x1 && y0 < y1) {
            keep(x0, y0, x1, y1);
            draw();
            display_cursor_drawn(x0, y0, x1, y1);
        }
    }
}

void cursor_presented(const struct framebuffer *visible, const struct framebuffer *source,
                      unsigned x, unsigned y, unsigned w, unsigned h) {
    if (!screen || visible != screen || !w || !h || x >= source->width || y >= source->height)
        return;
    if (w > source->width - x) w = source->width - x;
    if (h > source->height - y) h = source->height - y;
    /* Its pixels on the screen, rounded as kernel/graphics.c's scaler does. */
    uint64_t dw = gfx_width(visible), dh = gfx_height(visible), sw = source->width,
             sh = source->height;
    cursor_redrawn((unsigned)((x * dw + sw - 1) / sw), (unsigned)((y * dh + sh - 1) / sh),
                   (unsigned)(((x + w) * dw + sw - 1) / sw),
                   (unsigned)(((y + h) * dh + sh - 1) / sh));
}
