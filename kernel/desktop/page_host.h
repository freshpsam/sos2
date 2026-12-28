#ifndef SOS2_PAGE_HOST_H
#define SOS2_PAGE_HOST_H
#include "graphics.h"
#include "touch.h"
#include "memory/vm.h"
#include "user_abi.h"
/* The desktop on screen. sos2.scale=S among the boot arguments, S a
 * decimal number or "native", the default: the desktop and every page and
 * app draw S times as many pixels a side as the desktop has, up to the
 * screen's own (on a screen 1080 rows tall, 2.25) and SOS2_DESKTOP_PIXELS
 * in all (kernel/boot/layout.h), and the screen shows them as drawn
 * (display_draw_page) or, short of its own, scaled. At 1, all of them have
 * the desktop's pixels.
 * sos2.open=URL: a page opens URL once the network has an address, as if
 * typed in the address field and opened, and again whenever that page closes
 * (its process crashed); a URL the field would refuse stops the boot. For
 * unattended runs (docs/wpt.md). */
void page_host_init(struct framebuffer *screen, const char *bootargs);
void page_host_input(const struct pointer_event *event);
/* Built-in touchscreens can give the desktop their legacy pointer and, when
 * requested, a complete contact frame from the same report. */
bool page_host_touch_wanted(void);
void page_host_touch(const struct touch_frame *frame, const struct pointer_event *primary);
void page_host_keyboard(const struct user_event *event);
/* The phone's Home key returns to the desktop. Pages keep running. */
void page_host_home(void);
void page_host_wheel(const struct pointer_event *point, int32_t dx, int32_t dy);
/* A remote viewer's input (kernel/remote/desktop.c), which goes nowhere
 * while the screen is off, a key's release aside: its pointer, a finger at a
 * point of the desktop itself, not of a panel, with its wheel's steps (up is
 * positive); and its keys. */
void page_host_remote_pointer(const struct pointer_event *point, int32_t wheel);
void page_host_remote_key(const struct user_event *event);
void page_host_render(void);
/* Desktop or page damage ready to paint, including the next band of a large frame. */
bool page_host_frame_pending(void);
/* SYS_SURFACE_PRESENT, into the process's surface block (kernel/memory/vm.h):
 * the surface's start row, or USER_EAGAIN while the display draws the page's
 * pixels (its frames never mix), or another USER_E* value. */
struct page;
int32_t page_host_surface_present(unsigned slot, const struct vm_space *, unsigned surface,
                                  const struct user_surface_frame *, struct page **preview);
/* A test process has an offscreen page, never in the desktop's list. */
void page_host_preview_close(struct page *);
int32_t page_host_preview_copy(const struct page *, const struct vm_space *, user_ptr rgb);
/* About how long, in microseconds, a frame the shown page presents takes to
 * reach the screen (user_audio_status.display_us); 0 before one has. */
uint32_t page_host_display_latency_us(void);
/* The desktop's columns (kernel/desktop/display.h), which panels lay out in. */
unsigned page_host_surface_width(void);
/* A new process's surface (user_start), a web page's or an app's: the
 * desktop's page area at sos2.scale=, USER_SURFACE_HEIGHT rows of the
 * desktop's columns at 1. */
void page_host_surface_size(uint32_t *width, uint32_t *height);
void page_host_screen_active(bool active);
bool page_host_screen_on(void); /* not in standby */
/* SYS_EVENT_READ: up to count of the slot's events to address, and how many;
 * 0 when none waits. First of them what its surface has become, if its last
 * surface event no longer holds. page_host_event_pending says whether a read
 * would give any. */
int32_t page_host_event_read(unsigned slot, const struct vm_space *, user_ptr address,
                             uint32_t count);
bool page_host_event_pending(unsigned slot);
/* SYS_SURFACE_CONTROL. */
int32_t page_host_surface_keyboard(unsigned slot, unsigned enabled);
int32_t page_host_surface_multitouch(unsigned slot, unsigned enabled);
/* SYS_SURFACE_CONTROL(USER_SURFACE_HAPTIC): a buzz for each press the slot was
 * sent (four at most wait), until 250 ms after the latest; USER_EAGAIN without
 * one, or with the screen off. */
int32_t page_host_haptic_tap(unsigned slot);
void page_host_closed(unsigned slot);
/* A new slot: a web page, or the app it runs (kernel/desktop/apps.h). */
struct app;
bool page_host_opened(unsigned slot, const struct app *app);
/* The slot's process could not start. A web page with an address keeps its
 * entry, parked (true), so that it can be opened again; the slot of any other
 * closes. */
bool page_host_start_failed(unsigned slot);
void page_host_redraw(void);
/* Queue a bounded widget repaint in logical desktop coordinates. The painter
 * must overwrite its rectangle and stay inside it; repeated requests coalesce. */
void page_host_redraw_region(unsigned x, unsigned y, unsigned width, unsigned height,
                             void (*paint)(struct framebuffer *));
void page_host_network_status(bool addressed);
void page_host_remote_changed(void);
/* The top bar (bar.c; panels.h has what the desktop alone calls). The wall
 * time was set or lost: its clock follows. */
void desktop_bar_clock_status(void);
/* A volume key's step or, with step 0, a plug in the jack (the tablet's): the
 * header shows the level of the output in use in place of its battery for 2 s. */
void desktop_bar_volume(int step);
/* Why something does not work, NULL while it does: each new reason shows as a
 * transient top-bar notice. The USB device is the keyboard or mouse plugged
 * into the device's USB port (kernel/usb), whose reason goes with it. */
enum bar_device {
    BAR_DEVICE_STORAGE,
    BAR_DEVICE_RANDOM,
    BAR_DEVICE_TOUCH,
    BAR_DEVICE_USB_LINK,
    BAR_DEVICE_USB,
    BAR_DEVICES
};
void desktop_bar_device_error(enum bar_device device, const char *error);
/* A web page's initial URL for user_start.url on launch or resume, or NULL. */
const char *page_host_initial_url(unsigned slot);
int32_t page_host_browser_state(unsigned slot, const struct user_browser_state *);
/* SYS_BROWSER(USER_BROWSER_OPEN): the page in view opens an address in a new page. */
int32_t page_host_browser_open(unsigned slot, const char *url, size_t length);
/* SYS_BROWSER(USER_BROWSER_NOTICE): a page's line of text in the top bar for a while. */
int32_t desktop_bar_browser_notice(unsigned slot, const char *text, size_t length);
/* SYS_CLIPBOARD (USER_CLIPBOARD_WRITE and USER_CLIPBOARD_READ), from and to a
 * process's memory. */
int32_t page_host_clipboard_write(unsigned slot, const struct vm_space *, user_ptr text,
                                  size_t length);
int32_t page_host_clipboard_read(unsigned slot, const struct vm_space *, user_ptr buffer,
                                 size_t size);
/* The clipboard's text, length bytes without an end, for the desktop's own
 * fields; NULL when it is empty. */
const char *page_host_clipboard(size_t *length);
unsigned page_host_held_pages(void);
#endif
