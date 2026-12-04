#ifndef SOS2_DISPLAY_H
#define SOS2_DISPLAY_H
#include "fdt.h"
#include "user_abi.h"
/* The desktop: SCREEN_HEIGHT rows on every screen, as wide as the screen's
 * shape makes them (display_screen_width), its header the top WEB_TOP. */
#define SCREEN_HEIGHT (WEB_TOP + WEB_HEIGHT)
/* The desktop's width on a screen width by height as seen (a turned
 * panel's gfx_width and gfx_height): SCREEN_HEIGHT rows at its shape
 * (DISPLAY_COLUMNS, rounded), from WEB_WIDTH_MIN to WEB_WIDTH_MAX; 16:9
 * without a size. A PC whose monitor is squarer or wider shows bars
 * (boards/pc/kernel_board.c). */
#define DISPLAY_COLUMNS(width, height) \
    (((uint64_t)(width) * SCREEN_HEIGHT * 2 + (height)) / (2 * (uint64_t)(height)))
uint32_t display_screen_width(uint32_t width, uint32_t height);
/* Select the available QEMU display. Phone scanout is supplied by its loader. */
bool display_init(const struct platform_devices *, struct framebuffer *);
void display_poll(void);
/* A panic's: its message, drawn, shown. */
void display_flush_error(void);
/* Standby: the screen black, which the panels' backlights then leave
 * unseen; the Redmi 2 turns its display off instead. */
void display_blank(void);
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
/* Whether the display shows pages' GPU frames; false for good after a GPU
 * failure, and always on the phone. */
bool display_gpu_frames(void);
/* Show this region of the composition (its coordinates) again without copying
 * pixels: it shows a page whose GPU frames the display already holds. */
void display_damage(unsigned x, unsigned y, unsigned width, unsigned height);
/* The page host supplies trusted slot ownership and damage. UINT32_MAX selects
 * a desktop/overlay frame. The retained cache covers the full page viewport
 * (the screen's width by WEB_HEIGHT), of which the top height rows show; the
 * composition supplies the rest (the soft keyboard). Only GPU-frame pages are
 * shown shorter. */
void display_page_view(unsigned owner, unsigned height);
void display_page_changed(unsigned owner, unsigned x, unsigned y, unsigned width, unsigned height);
void display_page_scroll(unsigned owner, const struct user_pixel_scroll *);
void display_page_closed(unsigned owner);
/* The page presents CPU pixels again, after GPU frames (USER_GPU_PRESENT). */
void display_page_cpu_frames(unsigned owner);
/* For the mouse's cursor (kernel/cursor.c), drawn on the screen itself: a
 * region of drawing coordinates it drew, to show. */
void display_cursor_drawn(unsigned x0, unsigned y0, unsigned x1, unsigned y1);
#endif
