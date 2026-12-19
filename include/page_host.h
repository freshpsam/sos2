#ifndef SOS2_PAGE_HOST_H
#define SOS2_PAGE_HOST_H
#include "desktop_ui.h"
#include "kernel_graphics.h"
#include "touch.h"
#include "vm.h"
#include "user_abi.h"
/* The desktop on screen. sos2.scale=S among the boot arguments, S a
 * decimal number or "native", the default: the desktop and every page and
 * app draw S times as many pixels a side as the desktop has, up to the
 * screen's own (on a screen 1080 rows tall, 2.25) and SOS2_DESKTOP_PIXELS
 * in all (include/board.h), and the screen shows them as drawn
 * (display_draw_page) or, short of its own, scaled. At 1, all of them have
 * the desktop's pixels. */
void page_host_init(struct framebuffer *screen, const char *bootargs);
/* sos2.open=URL among the boot arguments: a page opens URL once the network
 * has an address, as if typed in the address field and opened, and again
 * whenever that page closes (its process crashed); a URL the field would
 * refuse stops the boot. For unattended runs (docs/wpt.md). */
void page_host_open_at_boot(const char *bootargs);
bool page_host_input(const struct pointer_event *event);
/* Built-in touchscreens can give the desktop their legacy pointer and, when
 * requested, a complete contact frame from the same report. */
bool page_host_touch_wanted(void);
void page_host_touch(const struct touch_frame *frame, const struct pointer_event *primary);
void page_host_keyboard(const struct user_event *event);
/* The phone's Home key returns to the desktop. Pages keep running. */
void page_host_home(void);
void page_host_wheel(const struct pointer_event *point, int32_t dx, int32_t dy);
/* A remote viewer's input (kernel/net/remote_desktop.c), which goes nowhere
 * while the screen is off, a key's release aside: its pointer, a finger at a
 * point of the desktop itself, not of a panel, with its wheel's steps (up is
 * positive); and its keys. */
void page_host_remote_pointer(const struct pointer_event *point, int32_t wheel);
void page_host_remote_key(const struct user_event *event);
void page_host_render(void);
/* Desktop or page damage ready to paint, including the next band of a large frame. */
bool page_host_frame_pending(void);
/* SYS_SURFACE_PRESENT, into the process's surface block (include/vm.h):
 * the surface's start row, or USER_EAGAIN while the display draws a scaled
 * page's pixels (its frames never mix), or another USER_E* value. */
struct page;
int32_t page_host_surface_present(unsigned slot, const struct vm_space *, unsigned surface,
                                  const struct user_surface_frame *, struct page **preview);
/* A test process has an offscreen page, never in the desktop's list. */
void page_host_preview_close(struct page *);
int32_t page_host_preview_copy(const struct page *, const struct vm_space *, user_ptr rgb);
/* About how long, in microseconds, a frame the shown page presents takes to
 * reach the screen (user_audio_status.display_us); 0 before one has. */
uint32_t page_host_display_latency_us(void);
/* The desktop's columns (include/display.h), which panels lay out in. */
unsigned page_host_surface_width(void);
/* A new process's surface (user_start), a web page's or an app's: the
 * desktop's page area at sos2.scale=, USER_SURFACE_HEIGHT rows of the
 * desktop's columns at 1. */
void page_host_surface_size(uint32_t *width, uint32_t *height);
/* A button CONTROL_HEIGHT tall, its label centred at the labels' size; marked
 * (chosen, or its program running), a green bar under the label, as under a
 * running app in the dock. */
void page_host_button(struct framebuffer *, unsigned x, unsigned y, unsigned width,
                      const char *text, bool marked);
/* Browser pages and nearby networks share two columns between the arrows.
 * Each card shows a title over a detail in smaller type. */
enum {
    PAGE_CARD_COLUMNS = 2,
    PAGE_CARD_HEIGHT = 56,
    PAGE_CARD_TITLE = (PAGE_CARD_HEIGHT - DESKTOP_PAIR_HEIGHT) / 2,
    PAGE_CARD_DETAIL = PAGE_CARD_TITLE + DESKTOP_DETAIL_OFFSET,
    PAGE_CARD_PITCH = PAGE_CARD_HEIGHT + DESKTOP_GAP,
    PAGE_ARROW_WIDTH = CONTROL_HEIGHT,
    PAGE_GRID_LEFT = DESKTOP_MARGIN + PAGE_ARROW_WIDTH + DESKTOP_GAP
};
#define PAGE_GRID_HEIGHT(rows) ((rows) * PAGE_CARD_PITCH - DESKTOP_GAP)
/* The arrows span the grid or dock. Once y is inside it, x selects a side. */
void page_host_arrows(struct framebuffer *, unsigned top, unsigned height, bool previous, bool next);
int page_host_arrow_at(unsigned x); /* -1, +1 or 0 */
struct page_column {
    unsigned x, width;
};
struct page_column page_host_card_column(unsigned column);
/* Row-major index in a grid starting at top, or -1 in a gap. */
int page_host_card_at(unsigned x, unsigned y, unsigned top);
void page_host_card(struct framebuffer *, unsigned x, unsigned y, unsigned width, const char *title,
                    const char *detail, bool dim);
void page_host_screen_active(bool active);
/* Whether the slot's surface is on screen: the shown page's or app's, with
 * the screen on and no panel over it (SYS_GAMEPAD_READ's pads are its). */
bool page_host_on_screen(unsigned slot);
/* SYS_EVENT_READ: up to count of the slot's events to address, and how many;
 * 0 when none waits. First of them what its surface has become, if its last
 * surface event no longer holds, and a USER_EVENT_COMMAND for a command that
 * waits. page_host_event_pending says whether a read would give any. */
int32_t page_host_event_read(unsigned slot, const struct vm_space *, user_ptr address,
                             uint32_t count);
bool page_host_event_pending(unsigned slot);
/* SYS_SURFACE_KEYBOARD. */
int32_t page_host_surface_keyboard(unsigned slot, unsigned enabled);
/* SYS_SURFACE_MULTITOUCH. */
int32_t page_host_surface_multitouch(unsigned slot, unsigned enabled);
/* SYS_HAPTIC_TAP: a buzz for each press the slot was sent (four at most wait),
 * until 250 ms after the latest; USER_EAGAIN without one, or with the screen
 * off. */
int32_t page_host_haptic_tap(unsigned slot);
void page_host_closed(unsigned slot);
/* A slot's process starts: a web page, or the app it runs (include/apps.h). */
struct app;
bool page_host_opened(unsigned slot, const struct app *app);
void page_host_start_failed(unsigned slot);
void page_host_redraw(void);
/* Queue a bounded widget repaint in logical desktop coordinates. The painter
 * must overwrite its rectangle and stay inside it; repeated requests coalesce. */
void page_host_redraw_region(unsigned x, unsigned y, unsigned width, unsigned height,
                             void (*paint)(struct framebuffer *, unsigned, unsigned));
/* A one-line text field as the desktop draws one (the address, the Wi-Fi
 * password), CONTROL_HEIGHT tall: text, already cut to what fits, with all
 * of it selected or, with cursor >= 0, a cursor before that character of it. */
void page_host_text_field(struct framebuffer *, unsigned x, unsigned y, unsigned width,
                          const char *text, bool selected, int cursor);
/* Paste the first line into a desktop field, or leave it intact on error.
 * Capacity includes the terminator. Returns a status message or NULL. */
const char *page_host_paste_field(char *text, unsigned capacity, unsigned *length,
                                 unsigned *cursor, bool *all);
void page_host_network_status(bool addressed);
void page_host_remote_changed(void);
void page_host_device_status(bool random_ready, bool storage_ready, bool session_only);
/* The wall time was set or lost: the header's clock follows. */
void page_host_clock_status(void);
/* A volume key or a plug in the jack (the tablet's): the header shows the
 * level of the output in use, 0 to steps, in place of its battery for 2 s. */
void page_host_volume(unsigned level, unsigned steps, bool headphones);
void page_host_entropy_status(bool ready, const char *error);
/* A touch screen or USB link that failed to start (the tablet's) shows its
 * error as a transient top-bar notice; NULL when it works. */
void page_host_touch_status(const char *error);
void page_host_usb_status(const char *error);
/* Why a keyboard or mouse plugged into the device's USB port does not work
 * (kernel/usb); NULL once it does, or once it is unplugged. */
void page_host_usb_device_status(const char *error);
bool page_host_browser_command(unsigned slot, struct user_browser_command *);
int32_t page_host_browser_state(unsigned slot, const struct user_browser_state *);
/* SYS_BROWSER_OPEN: the page in view opens an address in a new page. */
int32_t page_host_browser_open(unsigned slot, const struct user_browser_command *);
/* SYS_BROWSER_NOTICE: a page's line of text in the top bar for a while. */
int32_t page_host_browser_notice(unsigned slot, const char *text, size_t length);
/* SYS_CLIPBOARD_WRITE and SYS_CLIPBOARD_READ, from and to a process's
 * memory. */
int32_t page_host_clipboard_write(unsigned slot, const struct vm_space *, user_ptr text,
                                  size_t length);
int32_t page_host_clipboard_read(unsigned slot, const struct vm_space *, user_ptr buffer,
                                 size_t size);
unsigned page_host_held_pages(void);
#endif
