#ifndef SOS2_KERNEL_GRAPHICS_H
#define SOS2_KERNEL_GRAPHICS_H
#include <stdbool.h>
#include <stdint.h>
#include "graphics/pixels.h"
#include "user_abi.h"

/* Scale an XRGB8888 composition onto the screen, an upright XRGB8888 one or a
 * turned one of any format: the pixels whose nearest source sample lies in
 * this source-space rectangle, no others. Bounds are clipped. The source's
 * rows begin at its row start and wrap: its row y is stored in row
 * (start + y) % height (a page's surface, kernel/desktop/page_host.c,
 * gfx_ring_row). */
bool gfx_present_scaled(struct framebuffer *visible, const struct framebuffer *completed,
                        uint32_t start, uint32_t x, uint32_t y, uint32_t width, uint32_t height);
/* Whether the scaler draws a scanout width by height (as seen). */
bool gfx_scanout_fits(uint32_t width, uint32_t height);

/* Where row y of such a source is stored: row (start + y) % height. */
static inline uint32_t gfx_ring_row(uint32_t y, uint32_t start, uint32_t height) {
    return y < height - start ? y + start : y - (height - start);
}

/* Within a page surface width by height pixels (page_host_surface_size). */
static inline bool pixel_rect_valid(struct user_surface_rect r, unsigned width, unsigned height) {
    return r.width && r.height && r.x < width && r.y < height && r.width <= width - r.x &&
           r.height <= height - r.y;
}

static inline bool pixel_scroll_valid(const struct user_surface_scroll *s, unsigned width,
                                      unsigned height) {
    return pixel_rect_valid(s->rect, width, height) && (s->dx || s->dy) &&
           (int64_t)s->dx > -(int64_t)s->rect.width && (int64_t)s->dx < s->rect.width &&
           (int64_t)s->dy > -(int64_t)s->rect.height && (int64_t)s->dy < s->rect.height;
}

/* The least rectangle that holds both, in r, which is none yet while its
 * width is 0. */
static inline void pixel_rect_join(struct user_surface_rect *r, struct user_surface_rect add) {
    if (r->width) {
        uint32_t right = r->x + r->width, bottom = r->y + r->height;
        if (right < add.x + add.width) right = add.x + add.width;
        if (bottom < add.y + add.height) bottom = add.y + add.height;
        if (add.x > r->x) add.x = r->x;
        if (add.y > r->y) add.y = r->y;
        add.width = right - add.x;
        add.height = bottom - add.y;
    }
    *r = add;
}

/* Call after validation. Both boxes lie in the clip; the destination is the
 * retained part, leaving exposed pixels for the frame's following patches. */
static inline void pixel_scroll_boxes(const struct user_surface_scroll *s,
                                      struct user_surface_rect *src,
                                      struct user_surface_rect *dst) {
    unsigned ax = s->dx < 0 ? (unsigned)-s->dx : (unsigned)s->dx;
    unsigned ay = s->dy < 0 ? (unsigned)-s->dy : (unsigned)s->dy;
    *src = (struct user_surface_rect){s->rect.x + (s->dx < 0 ? ax : 0),
                                      s->rect.y + (s->dy < 0 ? ay : 0), s->rect.width - ax,
                                      s->rect.height - ay};
    *dst = (struct user_surface_rect){s->rect.x + (s->dx > 0 ? ax : 0),
                                      s->rect.y + (s->dy > 0 ? ay : 0), src->width, src->height};
}
#endif
