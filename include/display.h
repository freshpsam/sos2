#ifndef SOS2_DISPLAY_H
#define SOS2_DISPLAY_H
#include "fdt.h"
#include "user_abi.h"
/* The desktop: SCREEN_HEIGHT rows on every screen, as wide as the screen's
 * shape makes them (display_screen_width), its header the top SURFACE_TOP. */
#define SURFACE_TOP   48u
#define SCREEN_HEIGHT (SURFACE_TOP + USER_SURFACE_HEIGHT)
/* The desktop's width on a screen width by height as seen (a turned
 * panel's gfx_width and gfx_height): SCREEN_HEIGHT rows at its shape
 * (gfx_layout_columns), from USER_SURFACE_WIDTH_MIN to
 * USER_SURFACE_WIDTH_MAX; 16:9 without a size. A PC whose monitor is
 * squarer or wider shows bars (boards/pc/kernel_board.c). */
uint32_t display_screen_width(uint32_t width, uint32_t height);
/* sos2.scale=, the desktop and its pages at more of the screen's pixels
 * (kernel/protection/page_host.c): S in thousandths, or DISPLAY_SCALE_NATIVE
 * for the screen's own resolution, also without one. An invalid one panics. */
#define DISPLAY_SCALE_NATIVE UINT32_MAX
uint32_t display_scale(const char *args);
/* Adopt the loader's screen on boards that supply one. */
bool display_loader_framebuffer(const struct platform_devices *, struct framebuffer *);
bool display_init(const struct platform_devices *, struct framebuffer *);
void display_poll(void);
/* A panic's: its message, drawn, shown. */
void display_flush_error(void);
/* Standby: the screen black, which the panels' backlights then leave
 * unseen; the Redmi 2 turns its display off instead. */
void display_blank(void);
/* The source's region x, y, width by height, in its drawing coordinates
 * (struct framebuffer's columns and rows), drawn on the screen and shown. */
bool display_present_region(struct framebuffer *, const struct framebuffer *, unsigned x,
                            unsigned y, unsigned width, unsigned height);
bool display_present(struct framebuffer *, const struct framebuffer *);
/* display_present_region in two steps, for a region drawn a band of rows at a
 * time (kernel/protection/page_host.c): each band drawn, then the region shown
 * once all are, so that a panel sent frames on demand (the Nexus 5's) never
 * gets half of one. */
bool display_draw_region(struct framebuffer *, const struct framebuffer *, unsigned x, unsigned y,
                         unsigned width, unsigned height);
void display_show_region(struct framebuffer *, const struct framebuffer *, unsigned x, unsigned y,
                         unsigned width, unsigned height);
/* A page's or an app's own pixels (kernel/protection/page_host.c): its
 * surface `page`, whose rows begin at its row `start` and wrap
 * (gfx_present_scaled_region), fills the page area, the screen's rows below
 * the desktop's row SURFACE_TOP, at the screen's resolution, 1:1 when it is
 * the area's size and scaled otherwise. Drawn and shown as
 * display_draw_region and display_show_region do the desktop's regions; a
 * remote viewer is shown the desktop's composition instead. */
bool display_draw_page(struct framebuffer *, const struct framebuffer *page, unsigned start,
                       unsigned x, unsigned y, unsigned width, unsigned height);
void display_show_page(struct framebuffer *, const struct framebuffer *page, unsigned x,
                       unsigned y, unsigned width, unsigned height);
/* For the mouse's cursor (kernel/cursor.c), drawn on the screen itself: a
 * region of drawing coordinates it drew, to show. */
void display_cursor_drawn(unsigned x0, unsigned y0, unsigned x1, unsigned y1);
#endif
