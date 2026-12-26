#ifndef SOS2_GRAPHICS_H
#define SOS2_GRAPHICS_H
/* Drawing into a framebuffer, the desktop's and the apps' (sdk/graphics/graphics.c).
 * An app draws into a framebuffer of its surface's pixels (sos2_surface_width
 * by sos2_surface_height, XRGB8888) and shows it with sos2_surface_present
 * (<sos2.h>). It lays out in the desktop's pixels, gfx_layout_columns(width,
 * height, USER_SURFACE_HEIGHT) by USER_SURFACE_HEIGHT of them, which the
 * framebuffer's columns and rows spread over the surface's. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Little-endian packed formats from the simple-framebuffer binding. */
enum pixel_format { PIXEL_XRGB8888, PIXEL_RGB565, PIXEL_RGB888, PIXEL_ARGB8888 };

struct framebuffer {
    void *pixels; /* Untyped storage: 16-, 24- and 32-bit surfaces are supported. */
    uint32_t width, height, stride; /* height rows of width pixels, stride bytes apart */
    enum pixel_format format;
    /* A portrait panel showing the landscape desktop (the phones' and the
     * tablet's): what is drawn or scaled into it is turned a quarter, to
     * stand upright with the device's top on the left. Drawing coordinates
     * are then gfx_width by gfx_height, and drawn (x, y) is stored in row x
     * at column width - 1 - y. */
    bool turned;
    /* What gfx_rect and the rest draw in, when not the pixels themselves:
     * columns by rows of the desktop's pixels spread over the drawn
     * gfx_width by gfx_height. Each covers the pixels whose nearest of them
     * it is, as the kernel's scaler shows the desktop's pixels on a larger
     * screen, and text is drawn at the pixels' own resolution. 0: one
     * pixel each. */
    uint32_t columns, rows;
};

/* The size of what is drawn on fb: its rows' width and their count, or
 * those swapped on a turned panel. */
static inline uint32_t gfx_width(const struct framebuffer *fb) {
    return fb->turned ? fb->height : fb->width;
}

static inline uint32_t gfx_height(const struct framebuffer *fb) {
    return fb->turned ? fb->width : fb->height;
}

/* The drawing coordinates' extent: the columns and rows, or the pixels. */
static inline uint32_t gfx_columns(const struct framebuffer *fb) {
    return fb->columns ? fb->columns : gfx_width(fb);
}

static inline uint32_t gfx_rows(const struct framebuffer *fb) {
    return fb->rows ? fb->rows : gfx_height(fb);
}

/* The columns a surface width by height pixels lays out in when it shows
 * rows of the desktop's pixels: its shape at that many, rounded, as the
 * page host sizes surfaces (kernel/desktop/page_host.c). */
static inline uint32_t gfx_layout_columns(uint32_t width, uint32_t height, uint32_t rows) {
    if (!height) return width;
    uint64_t columns = ((uint64_t)width * rows * 2 + height) / (2 * (uint64_t)height);
    return columns > UINT32_MAX ? UINT32_MAX : (uint32_t)columns;
}

/* An app's framebuffer: a buffer of its surface's size, width by height
 * pixels, drawn in rows of the desktop's pixels (USER_SURFACE_HEIGHT) and
 * the columns that go with them, or for 0 rows in its own pixels. */
static inline struct framebuffer gfx_surface(uint32_t *pixels, uint32_t width, uint32_t height,
                                             uint32_t rows) {
    struct framebuffer fb = {.pixels = pixels, .width = width, .height = height,
                             .stride = width * 4, .format = PIXEL_ARGB8888, .turned = false,
                             .columns = rows ? gfx_layout_columns(width, height, rows) : 0,
                             .rows = rows};
    return fb;
}

/* The first of to pixels a side whose nearest of from pixels spread over
 * them is at or past from's pixel edge: where the kernel's scaler puts a
 * source's edge on a screen, and where a drawing coordinate lands among a
 * framebuffer's pixels. */
static inline uint32_t gfx_scaled_edge(uint32_t edge, uint32_t to, uint32_t from) {
    return (uint32_t)(((uint64_t)edge * to + from - 1) / from);
}

/* The pixel where fb's drawing coordinate x (or y) lands, as gfx_rect
 * fills: for a program's damage to present (sos2_surface_present). */
static inline uint32_t gfx_pixel_x(const struct framebuffer *fb, uint32_t x) {
    return fb->columns ? gfx_scaled_edge(x, gfx_width(fb), fb->columns) : x;
}

static inline uint32_t gfx_pixel_y(const struct framebuffer *fb, uint32_t y) {
    return fb->rows ? gfx_scaled_edge(y, gfx_height(fb), fb->rows) : y;
}

#ifdef __cplusplus
extern "C" {
#endif
void gfx_rect(struct framebuffer *fb, int x, int y, int w, int h, uint32_t color);
/* Text in the desktop's monospaced face: printable ASCII, others as ?. Its
 * characters are 6 times scale apart and their capitals 7 times scale tall
 * from y, rows 8 times scale apart. Some glyphs reach past that: to scale
 * above y (and a pixel, rounded) and left of x, and ten times scale below y.
 * What replaces a line clears as much (desktop_ui.h's desktop_clear_line). */
void gfx_text(struct framebuffer *fb, int x, int y, const char *text, unsigned scale,
              uint32_t color);
/* Width that gfx_text takes for the widest line of text, 6 times scale a
 * character but the last's gap. Use it to center labels. */
int gfx_text_width(const char *text, unsigned scale);
/* One character in gfx_text's face in the box of pixels (not drawing
 * coordinates) x, y, width by height: as large as a line of the face, its
 * ascender to its descender, is the box's height, centred across, and cut
 * to the box; in a box under 18 or over 254 pixels tall, the 5x7 dots as
 * large as fit. For a program that lays out in its surface's own pixels
 * (the terminal library's cells). */
void gfx_glyph(struct framebuffer *fb, int x, int y, int width, int height, char c,
               uint32_t color);
/* The width of a box height pixels tall that gfx_glyph's characters fill
 * side by side: their advance in the face at that size, rounded. */
int gfx_glyph_width(int height);
/* One line of text, cut to the characters that fit width pixels and at its
 * first line break. */
void gfx_text_within(struct framebuffer *fb, int x, int y, const char *text, unsigned scale,
                     uint32_t color, unsigned width);
/* Draw a width x height ARGB8888 image; pixels with alpha below 128 are
 * transparent and leave the surface untouched. */
void gfx_image(struct framebuffer *fb, int x, int y, int width, int height, const uint32_t *pixels);
#ifdef __cplusplus
}
#endif
#endif
