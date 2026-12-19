#ifndef SOS2_KERNEL_GRAPHICS_H
#define SOS2_KERNEL_GRAPHICS_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sos2/graphics.h>

/* Cancellation ends an uncertain gesture without treating it as a click. */
struct pointer_event {
    uint32_t x, y;
    bool down, cancelled;
};

bool gfx_framebuffer_valid(const struct framebuffer *fb);
/* Present a complete, non-overlapping native-format image. Only changed pixels
 * are written to the visible surface; padding is untouched. This is not vsync.
 * Neither may be turned. */
bool gfx_present(struct framebuffer *visible, const struct framebuffer *completed);
/* Scale an XRGB8888 composition into any supported scanout format, turned
 * when the scanout is. */
bool gfx_present_scaled(struct framebuffer *visible, const struct framebuffer *completed);
/* Update only pixels whose nearest source sample lies in this source-space
 * rectangle. Bounds are clipped; untouched scanout pixels are not read. The
 * source's rows begin at its row start and wrap: its row y is stored in row
 * (start + y) % height (a page's surface, kernel/protection/page_host.c,
 * gfx_ring_row). */
bool gfx_present_scaled_region(struct framebuffer *visible, const struct framebuffer *completed,
                               uint32_t start, uint32_t x, uint32_t y, uint32_t width,
                               uint32_t height);
/* Whether the scaler draws a scanout width by height (as seen). */
bool gfx_scanout_fits(uint32_t width, uint32_t height);

/* Where row y of such a source is stored: row (start + y) % height. */
static inline uint32_t gfx_ring_row(uint32_t y, uint32_t start, uint32_t height) {
    return y < height - start ? y + start : y - (height - start);
}

/* gfx_text in 5x7 pixel glyphs, each dot scale square: for the kernel's
 * error screen, which draws without the face's renderer. */
void gfx_text_dots(struct framebuffer *fb, int x, int y, const char *text, unsigned scale,
                   uint32_t color);
#endif
