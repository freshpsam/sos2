#ifndef SOS2_PAGE_HOST_H
#define SOS2_PAGE_HOST_H
#include "graphics.h"
#include "touch.h"
#include "vm.h"
#include "user_abi.h"
void page_host_init(struct framebuffer *screen);
/* sos2.open=URL among the boot arguments: a page opens URL once the network
 * has an address, as if typed in the address field and opened, and again
 * whenever that page closes (its process crashed); a URL the field would
 * refuse stops the boot. For unattended runs (docs/wpt.md). */
void page_host_open_at_boot(const char *bootargs);
bool page_host_input(const struct pointer_event *event);
/* Built-in touchscreens can give the shell their legacy pointer and, when
 * requested, a complete contact frame from the same report. */
bool page_host_touch_wanted(void);
void page_host_touch(const struct touch_frame *frame, const struct pointer_event *primary);
void page_host_keyboard(const struct user_event *event);
/* The phone's Home key: the desktop, from a page, an app or the Wi-Fi
 * screen; pages keep running. */
void page_host_home(void);
void page_host_wheel(const struct pointer_event *point, int32_t dx, int32_t dy);
/* A remote viewer's input (kernel/net/remote_desktop.c), which goes nowhere
 * while the screen is off, a key's release aside: its pointer, a finger at a
 * point of the desktop itself, not of a panel, with its wheel's steps (up is
 * positive); and its keys. */
void page_host_remote_pointer(const struct pointer_event *point, int32_t wheel);
void page_host_remote_key(const struct user_event *event);
void page_host_render(void);
/* Page pixels still to compose, including the next band of a large frame. */
bool page_host_frame_pending(void);
/* SYS_SURFACE_PRESENT. */
int32_t page_host_surface_present(unsigned slot, const struct vm_space *,
                                  const struct user_surface_frame *);
/* About how long, in microseconds, a frame the shown page presents takes to
 * reach the screen (user_audio_status.display_us); 0 before one has. */
uint32_t page_host_display_latency_us(void);
/* Every surface's width, the screen's (include/display.h). */
unsigned page_host_surface_width(void);
/* The desktop's measures, its Wi-Fi screen's too: 16-pixel margins at the
 * sides; buttons and text fields 36 pixels tall, a button 104 wide (a
 * password's eight characters at the labels' size), as wide as two with
 * their gap, or, for a pair that takes a row (the Wi-Fi screen's), half the
 * width between the margins each, 12 apart; 6 pixels between the buttons, fields or cards of one group and
 * 12 between groups, the top bar being one, with 6 above and below its
 * buttons. Text starts at the margin, and 8 pixels inside a field or card. */
enum {
    DESKTOP_MARGIN = 16,
    DESKTOP_GAP = 6,
    DESKTOP_SPACE = 12,
    CONTROL_HEIGHT = 36,
    BUTTON_WIDTH = 104,
    BUTTON_PITCH = BUTTON_WIDTH + DESKTOP_GAP,
    WIDE_BUTTON = BUTTON_PITCH + BUTTON_WIDTH
};
/* A button CONTROL_HEIGHT tall, its label centred at the labels' size; marked
 * (chosen, or its program running), a green bar under the label, as under a
 * running app in the dock. */
void page_host_button(struct framebuffer *, unsigned x, unsigned y, unsigned width,
                      const char *text, bool marked);
/* The desktop's cards, the open pages and the Wi-Fi screen's networks:
 * CARD_HEIGHT tall, in as many columns at least CARD_MIN wide as fit between
 * the margins (PAGE_CARD_COLUMNS of a width), each card_width wide, a gap
 * between them both ways (CARD_PITCH down; across, a pixel more where the
 * width leaves some, so that the last column ends at the margin). card_x: a
 * column's left edge. card_at: the card at (x, y) of a grid whose first row
 * is at top, as row * columns + column; -1 between them. A card shows a
 * title, as much as fits, over a detail in small type; a dim one cannot be
 * opened as it is (a parked page, a network whose security is not
 * supported). */
enum {
    PAGE_CARD_HEIGHT = 56,
    PAGE_CARD_PITCH = PAGE_CARD_HEIGHT + DESKTOP_GAP,
    PAGE_CARD_MIN = 240
};
#define PAGE_CARD_COLUMNS(width) \
    (((width) - 2 * DESKTOP_MARGIN + DESKTOP_GAP) / (PAGE_CARD_MIN + DESKTOP_GAP))
unsigned page_host_card_columns(void);
unsigned page_host_card_width(void);
unsigned page_host_card_x(unsigned column);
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
void page_host_network_status(const char *);
void page_host_device_status(bool random_ready, bool storage_ready, bool session_only);
/* The wall time was set or lost: the header's clock follows. */
void page_host_clock_status(void);
/* A volume key or a plug in the jack (the tablet's): the header shows the
 * level of the output in use, 0 to steps, in place of its clock for 2 s. */
void page_host_volume(unsigned level, unsigned steps, bool headphones);
void page_host_entropy_status(bool ready, const char *error);
/* A touch screen or USB link that failed to start (the tablet's) says why
 * in the top bar's status lines; NULL when it works. */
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
int32_t page_host_clipboard_write(const struct vm_space *, user_ptr text, size_t length);
int32_t page_host_clipboard_read(const struct vm_space *, user_ptr buffer, size_t size);
#endif
