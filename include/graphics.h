#ifndef SOS2_GRAPHICS_H
#define SOS2_GRAPHICS_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "gfx.h"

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
 * rectangle. Bounds are clipped; untouched scanout pixels are not read. */
bool gfx_present_scaled_region(struct framebuffer *visible, const struct framebuffer *completed,
                               uint32_t x, uint32_t y, uint32_t width, uint32_t height);
#endif
