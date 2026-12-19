#ifndef SOS2_CURSOR_H
#define SOS2_CURSOR_H
#include <stdbool.h>
#include <stdint.h>
#include "kernel_graphics.h"

/* A mouse's cursor (kernel/cursor.c): an arrow drawn over the screen, what
 * it covers kept and put back when it moves or hides. Coordinates are the
 * screen's drawing ones (gfx_width by gfx_height, so a turned panel's too),
 * and the arrow is scale_num / scale_den times its 12 by 19 pixels. */
void cursor_init(struct framebuffer *screen, unsigned scale_num, unsigned scale_den);
/* The arrow's tip at (x, y), drawn there now. */
void cursor_show(uint32_t x, uint32_t y);
void cursor_hide(void);
/* The screen was drawn over in [x0, x1) x [y0, y1) of its drawing
 * coordinates: what the arrow covers there is kept again and the arrow drawn
 * back. */
void cursor_redrawn(unsigned x0, unsigned y0, unsigned x1, unsigned y1);
/* The same for a region of source scaled onto visible (kernel/display.c),
 * when visible is the cursor's screen. */
void cursor_presented(const struct framebuffer *visible, const struct framebuffer *source,
                      unsigned x, unsigned y, unsigned width, unsigned height);
#endif
