#ifndef SOS2_PIXELS_H
#define SOS2_PIXELS_H
/* What the drawing library shares with the kernel, which draws with it and
 * scales what it drew to the screen (kernel/desktop/graphics.c). */
#include <sos2/graphics.h>

static inline unsigned bytes_per_pixel(enum pixel_format format) {
    switch (format) {
        case PIXEL_RGB565: return 2;
        case PIXEL_RGB888: return 3;
        case PIXEL_XRGB8888:
        case PIXEL_ARGB8888: return 4;
        default: return 0;
    }
}

/* A colour as an RGB565 pixel, and stored as an RGB888 one's three bytes. */
static inline uint16_t rgb565(uint32_t color) {
    return (uint16_t)(((color >> 8) & 0xf800) | ((color >> 5) & 0x7e0) | ((color >> 3) & 0x1f));
}

static inline void put_rgb888(unsigned char *p, uint32_t color) {
    p[0] = (uint8_t)color;
    p[1] = (uint8_t)(color >> 8);
    p[2] = (uint8_t)(color >> 16);
}

bool gfx_framebuffer_valid(const struct framebuffer *fb);

/* gfx_text in 5x7 pixel glyphs, each dot scale square: for the kernel's
 * error screen, which draws without the face's renderer. */
void gfx_text_dots(struct framebuffer *fb, int x, int y, const char *text, unsigned scale,
                   uint32_t color);
#endif
