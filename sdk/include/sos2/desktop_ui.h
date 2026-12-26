#ifndef SOS2_DESKTOP_UI_H
#define SOS2_DESKTOP_UI_H
#include <sos2/graphics.h>

/* The desktop, keyboard and system programs share these measurements.
 * A wide button spans two buttons and their gap. Groups are a space apart.
 * Text starts at the margin or one inset inside a field or card. */
enum {
    DESKTOP_MARGIN = 16,
    DESKTOP_INSET = 8,
    DESKTOP_GAP = 6,
    DESKTOP_SPACE = 12,
    CONTROL_HEIGHT = 36,
    BUTTON_WIDTH = 104,
    BUTTON_PITCH = BUTTON_WIDTH + DESKTOP_GAP,
    WIDE_BUTTON = BUTTON_PITCH + BUTTON_WIDTH,

    /* gfx_text's capitals stand about seven rows tall, and an eighth row
     * spaces lines, which the face's descenders reach into. */
    DESKTOP_SCALE = 2,
    DESKTOP_ADVANCE = 6 * DESKTOP_SCALE,
    DESKTOP_SMALL_HEIGHT = 7,
    DESKTOP_TEXT_HEIGHT = DESKTOP_SMALL_HEIGHT * DESKTOP_SCALE,
    /* A title and a detail line, in either order. */
    DESKTOP_DETAIL_OFFSET = DESKTOP_TEXT_HEIGHT + DESKTOP_INSET,
    DESKTOP_PAIR_HEIGHT = DESKTOP_DETAIL_OFFSET + DESKTOP_SMALL_HEIGHT,
    DESKTOP_TITLE_OFFSET = (CONTROL_HEIGHT - DESKTOP_PAIR_HEIGHT) / 2,
    DESKTOP_STATUS_OFFSET = DESKTOP_TITLE_OFFSET + DESKTOP_DETAIL_OFFSET
};

enum {
    DESKTOP_BACKGROUND = 0x17232c,
    DESKTOP_BAND = 0x1c2c35,
    DESKTOP_PANEL = 0x0f181d,
    DESKTOP_TEXT = 0xf1f5f6,
    DESKTOP_MUTED = 0xb9c9d0,
    DESKTOP_BUTTON = 0x31515c,
    DESKTOP_PRESSED = 0x4a6c78,
    DESKTOP_DISABLED = 0x22363f,
    DESKTOP_ACCENT = 0x61e0bd,
    DESKTOP_WARNING = 0xef7766
};

/* Clears a line of gfx_text, width wide, for the text that replaces it: all
 * that its glyphs may ink, which is more than the line's own rows. The box
 * begins INK_ABOVE rows above y and INK_LEFT columns left of x and is INK_ROWS
 * tall, each times scale: a glyph's top lies up to one above y, and rounding to
 * pixels can add one. Whoever presents the change presents the box. */
enum { DESKTOP_INK_ABOVE = 2, DESKTOP_INK_LEFT = 1, DESKTOP_INK_ROWS = DESKTOP_INK_ABOVE + 10 };
static inline void desktop_clear_line(struct framebuffer *screen, int x, int y, int width,
                                      int scale, uint32_t fill) {
    gfx_rect(screen, x - DESKTOP_INK_LEFT * scale, y - DESKTOP_INK_ABOVE * scale,
             width + DESKTOP_INK_LEFT * scale, DESKTOP_INK_ROWS * scale, fill);
}

static inline void desktop_label(struct framebuffer *screen, int x, int y, int width, int height,
                                 const char *label, int scale, uint32_t ink) {
    gfx_text(screen, x + (width - gfx_text_width(label, scale)) / 2,
             y + (height - DESKTOP_SMALL_HEIGHT * scale) / 2, label, scale, ink);
}

static inline void desktop_button(struct framebuffer *screen, int x, int y, int width,
                                  const char *label, uint32_t fill, uint32_t ink) {
    gfx_rect(screen, x, y, width, CONTROL_HEIGHT, fill);
    desktop_label(screen, x, y, width, CONTROL_HEIGHT, label, DESKTOP_SCALE, ink);
}

/* Small text that ends at x. */
static inline void desktop_text_right(struct framebuffer *screen, int x, int y, const char *text,
                                      uint32_t ink) {
    gfx_text(screen, x - gfx_text_width(text, 1), y, text, 1, ink);
}

/* Remote and Update show a value under a small label. A long release name
 * can use small type even on the narrowest display. */
static inline void desktop_info(struct framebuffer *screen, int x, int y, int width, int height,
                                const char *label, const char *value, const char *detail) {
    gfx_rect(screen, x, y, width, height, DESKTOP_PANEL);
    int room = width - 2 * DESKTOP_INSET;
    x += DESKTOP_INSET;
    y += (height - DESKTOP_PAIR_HEIGHT) / 2;
    gfx_text(screen, x, y, label, 1, DESKTOP_MUTED);
    if (detail) desktop_text_right(screen, x + room, y, detail, DESKTOP_MUTED);
    int scale = gfx_text_width(value, DESKTOP_SCALE) <= room ? DESKTOP_SCALE : 1;
    y += DESKTOP_SMALL_HEIGHT + DESKTOP_INSET +
         (DESKTOP_TEXT_HEIGHT - DESKTOP_SMALL_HEIGHT * scale) / 2;
    gfx_text(screen, x, y, value, scale, DESKTOP_TEXT);
}
#endif
