#ifndef SOS2_PANELS_H
#define SOS2_PANELS_H
#include "graphics.h"
#include "touch.h"
#include "user_abi.h"

/* What the desktop shows besides pages, each in a file of its own, as
 * page_host.c calls it: in the desktop's coordinates, with press and release
 * the events at which the button or finger went down and up. */

/* The top bar (bar.c): its buttons, a page's title or a notice, and the clock,
 * the load, the battery or the volume. */
enum { BAR_CLOSE, BAR_HOME, BAR_WIFI, BAR_REMOTE, BAR_UPDATE, BAR_NOTICE };
int desktop_bar_hit(unsigned x, unsigned y); /* what a tap there is on, or -1 */
void desktop_bar_action(int hit);
void desktop_bar_render(struct framebuffer *);
/* Every turn of the loop: what the bar shows changes with time. */
void desktop_bar_tick(void);
/* The screen comes on: the load is measured anew. */
void desktop_bar_wake(void);
void desktop_bar_title_changed(void);
/* A notice of what failed; NULL takes the last one off. */
void desktop_bar_error(const char *text);
/* The next redraw is without the notice of slot's page or, with UINT32_MAX,
 * an error: whether there was one. */
bool desktop_bar_drop(unsigned slot);

/* The home screen (home.c): the address, the open pages, the apps and the
 * Shells. */
void desktop_home_close(void);
bool desktop_home_editing(void); /* the address */
void desktop_home_edit_address(void);
void desktop_home_hide_keyboard(void);
void desktop_home_pointer(const struct pointer_event *, bool press, bool release);
void desktop_home_wheel(unsigned y, int32_t dy);
void desktop_home_key(const struct user_event *, char text);
void desktop_home_render(struct framebuffer *);
void desktop_home_address_render(struct framebuffer *); /* the field alone */
struct page;
void desktop_home_turn_to(const struct page *); /* its list shows it */
/* The page address text names, as the address field's Open takes it. */
bool desktop_home_url(const char *text, char out[USER_BROWSER_URL_MAX + 1]);

/* The Wi-Fi panel (wifi_screen.c). */
void desktop_wifi_close(void);
bool desktop_wifi_editing(void);
void desktop_wifi_hide_keyboard(void);
void desktop_wifi_pointer(const struct pointer_event *, bool press, bool release);
void desktop_wifi_key(const struct user_event *, char text);
void desktop_wifi_render(struct framebuffer *);

/* The Remote panel (remote_screen.c). */
enum remote_size { REMOTE_NONE, REMOTE_DEFAULT, REMOTE_VIDEO };
enum remote_size desktop_remote_hit(unsigned x, unsigned y);
void desktop_remote_render(struct framebuffer *, unsigned default_rows, bool ready_to_switch);
#endif
