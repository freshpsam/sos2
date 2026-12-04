#include "page_host.h"
#include "audio.h"
#include "platform.h"
#include "screen_keyboard.h"
#include "process.h"
#include "desktop_wifi.h"
#include "remote_desktop.h"
#include "system_clock.h"
#include "battery.h"
#include "display.h"
#include "pixel_frame.h"
#include "apps.h"
#include "haptics.h"

/* The shell owns focus and bounded event queues as well as presentation. */
#define EVENT_COUNT 128u

struct page {
    struct page *next;
    unsigned slot, head, count, viewport;
    bool ready, keyboard_wanted;
    bool back_key; /* SYS_BACK_KEY: Back arrives as key 158 */
    /* SYS_HAPTIC_TAP: presses sent here that may each still get a buzz, until
     * tap_until, 250 ms after the latest. */
    unsigned taps;
    uint64_t tap_until;
    /* GPU frames (USER_GPU_PRESENT): the compositor draws the page from its
     * GPU snapshot, and pixels below are stale until a whole CPU frame. */
    bool gpu_frames;
    /* The app this slot runs (include/apps.h), or NULL for a web page. Apps
     * start from the dock and stay out of the open pages' cards. */
    const struct app *app;
    /* parked: its process gave its memory back (park_for_memory), and
     * opening it starts it again at browser.url. shown: when it was last on
     * screen. */
    bool parked;
    uint64_t shown;
    struct user_input_event events[EVENT_COUNT];
    struct user_browser_state browser;
    struct user_browser_command command;
    uint32_t pixels[]; /* screen_width by WEB_HEIGHT */
};

/* The screen's width, which pages' surfaces share: its shape at
 * SCREEN_HEIGHT rows (display_screen_width). Cached: row loops read it. */
static unsigned screen_width __attribute__((section(".cpu_private")));

static unsigned page_pages(void) {
    return (unsigned)((sizeof(struct page) + (size_t)screen_width * WEB_HEIGHT * 4 + PAGE_SIZE -
                       1) /
                      PAGE_SIZE);
}

static struct page *pages;

static struct page *page(unsigned slot) {
    for (struct page *p = pages; p; p = p->next)
        if (p->slot == slot) return p;
    return 0;
}

static unsigned page_count(void) {
    unsigned n = 0;
    for (struct page *p = pages; p; p = p->next)
        if (!p->app) ++n;
    return n;
}

static unsigned page_offset;

/* The desktop under its top bar, in groups DESKTOP_SPACE apart (the bar
 * keeps half of the first under its buttons): the address row, the open
 * pages as cards in as many columns as the width takes, and along the
 * bottom the dock: the system programs' buttons over the apps'. */
enum {
    ADDRESS_Y = WEB_TOP + DESKTOP_GAP,
    LIST_TOP = ADDRESS_Y + CONTROL_HEIGHT + DESKTOP_SPACE,
    CARD_HEIGHT = PAGE_CARD_HEIGHT,
    CARD_PITCH = PAGE_CARD_PITCH,
    ACTION_APP = 500,
    ACTION_PAGE = 1000,
    APP_BUTTON = 72,
    APP_PITCH = APP_BUTTON + DESKTOP_GAP,
    TAP_WINDOW_US = 250000,
    TAP_CREDITS = 4,
    VOLUME_SHOWN_US = 2000000
};

static unsigned list_bottom(void), list_rows(void), title_left(void), title_right(void),
    status_left(void);
static void title_render(struct framebuffer *, unsigned, unsigned);
static int list_drag_y;
static unsigned list_drag_offset;
static bool list_dragging;
static void scroll_pages(int offset);
static void page_list_render(struct framebuffer *, unsigned, unsigned);

static struct framebuffer *display;
static bool dirty, pressed;

/* The cards (page_host.h): the screen is at least WEB_WIDTH_MIN wide, two
 * columns. */
unsigned page_host_card_columns(void) { return PAGE_CARD_COLUMNS(screen_width); }

unsigned page_host_card_width(void) {
    unsigned columns = page_host_card_columns();
    return (screen_width - 2 * DESKTOP_MARGIN - DESKTOP_GAP * (columns - 1)) / columns;
}

unsigned page_host_card_x(unsigned column) {
    unsigned columns = page_host_card_columns(),
             spare = screen_width - 2 * DESKTOP_MARGIN - page_host_card_width();
    return DESKTOP_MARGIN + (columns > 1 ? column * spare / (columns - 1) : 0);
}

int page_host_card_at(unsigned x, unsigned y, unsigned top) {
    unsigned columns = page_host_card_columns(), width = page_host_card_width();
    if (y < top || (y - top) % CARD_PITCH >= CARD_HEIGHT) return -1;
    for (unsigned column = 0; column < columns; ++column)
        if (x >= page_host_card_x(column) && x < page_host_card_x(column) + width)
            return (int)((y - top) / CARD_PITCH * columns + column);
    return -1;
}

/* page_offset is the first card row shown; the list scrolls a row at a time. */
static void scroll_pages(int offset) {
    unsigned columns = page_host_card_columns(), rows = (page_count() + columns - 1) / columns,
             last = rows > list_rows() ? rows - list_rows() : 0;
    unsigned next = offset < 0 ? 0 : (unsigned)offset > last ? last : (unsigned)offset;
    if (next != page_offset && list_rows()) {
        page_offset = next;
        page_host_redraw_region(0, LIST_TOP, screen_width, list_bottom() - LIST_TOP,
                                page_list_render);
    }
}

static bool address_damage, frame_presented;
/* Page view that the composition last showed in full; drivers may cache it. */
static uint32_t composed_view = UINT32_MAX;
static bool screen_active;

static struct {
    unsigned left, top, right, bottom;
} web_damage;

/* The display scales on the CPU, a page's frame a band of rows a turn:
 * scaling a video frame took the Nexus 5 1.4 ms, all of it holding CPU 0's
 * loop and every system call. A pass copies the damaged
 * rows into the composition at once, so that a frame the page presents
 * meanwhile waits for the next pass rather than mixing with this one, scales
 * rows of WEB_BAND_PIXELS a turn (about 0.3 ms on the Nexus 5), and shows the
 * region once the last band is in. Rows from next to bottom are left (none
 * when they are equal). */
static struct {
    unsigned left, width, top, next, bottom;
} web_pass;

enum { WEB_BAND_PIXELS = 16384 };

/* Scroll and change hints (display_page_scroll, display_page_changed) for the
 * page the composition shows. A driver that keeps the page's view on its GPU
 * (virgl) takes the pixels a hint names from the screen, so a hint reaches it
 * with those pixels: at the end of the pass that scales them. Given at the
 * present, a GPU job between it and the next render would move the GPU's
 * copy while the strips it took still held the frame before, a flash of the
 * old frame as pages scrolled. A scroll after other hints changes the page's
 * whole view, as the driver would have taken it. pass_hints go with the
 * pass. */
enum { HINT_RECTS = 2 * USER_FRAME_RECTS };
struct page_hints {
    bool queued; /* slot's hints wait */
    bool scrolled, whole;
    unsigned slot, count;
    struct user_pixel_scroll scroll;
    struct user_pixel_rect rects[HINT_RECTS];
};
/* Cached, as CPU 0 alone reads them, every turn; zero is empty. */
static struct page_hints hints __attribute__((section(".cpu_private"))),
    pass_hints __attribute__((section(".cpu_private")));

/* Empty: rects past count are never read. */
static void hints_clear(struct page_hints *h) {
    h->queued = h->scrolled = h->whole = false;
    h->count = 0;
}

/* True when there were hints to deliver. */
static bool hints_deliver(struct page_hints *h) {
    if (!h->queued) return false;
    if (h->whole) display_page_changed(h->slot, 0, 0, screen_width, WEB_HEIGHT);
    else {
        if (h->scrolled) display_page_scroll(h->slot, &h->scroll);
        for (unsigned i = 0; i < h->count; ++i)
            display_page_changed(h->slot, h->rects[i].x, h->rects[i].y, h->rects[i].width,
                                 h->rects[i].height);
    }
    hints_clear(h);
    return true;
}

/* The queued hints now, after the older ones of the pass still drawing
 * the same page, which the driver must take first. */
static void hints_flush(void) {
    if (hints.queued && pass_hints.queued && pass_hints.slot == hints.slot)
        hints_deliver(&pass_hints);
    hints_deliver(&hints);
}

static void hint(unsigned slot, const struct user_pixel_scroll *s, const struct user_pixel_rect *r) {
    if (!hints.queued || hints.slot != slot) {
        hints_flush();
        hints.queued = true;
        hints.slot = slot;
    }
    if (hints.whole) return;
    if (s && (hints.scrolled || hints.count)) hints.whole = true;
    else if (s) {
        hints.scroll = *s;
        hints.scrolled = true;
    } else if (hints.count == HINT_RECTS) hints.whole = true;
    else hints.rects[hints.count++] = *r;
}

/* How long a frame the shown page presents takes to reach the screen, which
 * a page's video is shown that much ahead of its sound by
 * (user_audio_status.display_us): from a present to when the display shows
 * the composition that took it, each present once, averaged. More than
 * LATENCY_MAX_US is a standby or a switch, not a frame's way, and is left
 * out. */
enum { LATENCY_MAX_US = 250000 };

static uint64_t presented_us __attribute__((section(".cpu_private"))),
    pass_presented_us __attribute__((section(".cpu_private"))),
    probed_us __attribute__((section(".cpu_private")));
static uint32_t latency_us __attribute__((section(".cpu_private")));

/* The composition has just taken the page's pixels as presented at
 * `presented`, and the display shown the region that holds them. */
static void probe_handoff(uint64_t presented) {
    if (presented == probed_us) return;
    probed_us = presented;
    uint64_t at = time_us();
    if (at < presented || at - presented > LATENCY_MAX_US) return;
    int32_t sample = (int32_t)(at - presented);
    latency_us = latency_us ? (uint32_t)((int32_t)latency_us + (sample - (int32_t)latency_us) / 8)
                            : (uint32_t)sample;
}

uint32_t page_host_display_latency_us(void) { return latency_us; }

/* A page's view the drivers must forget: its queued hints go with it. */
static void view_closed(unsigned slot) {
    if (hints.queued && hints.slot == slot) hints_clear(&hints);
    if (pass_hints.queued && pass_hints.slot == slot) hints_clear(&pass_hints);
    display_page_closed(slot);
}

static struct widget_damage {
    unsigned x, y, width, height;
    void (*paint)(struct framebuffer *, unsigned, unsigned);
} widget_damage[8];

static unsigned widget_count;
static uint64_t keyboard_damage;

/* device_message: why the touch screen, the USB link, then a USB keyboard
 * or mouse plugged into the device, is unavailable. */
enum { DEVICE_TOUCH, DEVICE_USB, DEVICE_USB_HOST, DEVICES };

static char entropy_message[73], device_message[DEVICES][73];
static bool entropy_ready, storage_ready, storage_session;
static unsigned selected, current_modifiers;
static int toolbar_press = -1, focused = -1, pointer_owner = -1, soft_owner = -1, key_owners[256];
static struct screen_keyboard keyboard;
/* CPU-only retained composition, screen_width by SCREEN_HEIGHT. Device queues
 * take their own snapshots; no DMA engine sees this cached surface or the
 * CPU-private section directly. */
static uint32_t composition_pixels[WEB_WIDTH_MAX * SCREEN_HEIGHT]
    __attribute__((aligned(4096), section(".cpu_private")));
static struct framebuffer composition;
static bool panel, address_edit, address_all;
static char address[BROWSER_URL_MAX + 1];
/* sos2.open's URL, which the render opens after the first address and
 * again whenever its page closes (its process ended: a crash); an open or a
 * start that fails (no memory yet) is tried again a second later. */
static char boot_url[BROWSER_URL_MAX + 1];
static bool boot_url_due __attribute__((section(".cpu_private"))), boot_url_opened;
static unsigned boot_slot = UINT32_MAX;
static uint64_t boot_url_retry_at __attribute__((section(".cpu_private")));
static unsigned address_length, address_cursor, address_offset;
static int panel_press = -1;
/* The app a launcher press is on: an install or removal while the finger is
 * down can give its index to another app. */
static const struct app *pressed_app;
static const char *browser_message;
static void soft_cancel(void);
static void update_keyboard(void);
static void browser_panel(bool open);
static void browser_action(unsigned action);
static bool navigate_address(const char *text, char out[BROWSER_URL_MAX + 1]);
static int32_t open_url(const char *url);
static void address_key(const struct user_input_event *, char text);
static void status_tick(void);
static void status_render(struct framebuffer *, unsigned, unsigned);
static uint64_t status_minute = UINT64_MAX;
static struct battery_view status_battery;
/* When status_tick next reads the clock and the battery: the clock shows
 * minutes, and both change slowly, so not every turn (that read the timer and
 * divided its time by 60 s in 64 bits). */
static uint64_t status_next;

enum { STATUS_PERIOD_US = 100000 };

/* The volume shown until volume_until (0: the clock is). */
static unsigned volume_level, volume_steps;
static bool volume_headphones;
static uint64_t volume_until;

enum {
    ACTION_ADDRESS = 100,
    ACTION_OPEN,
    ACTION_CLOSE,
    ACTION_WIFI,
    ACTION_REMOTE,
    ACTION_UPDATER,
    ACTION_FILER,
    ACTION_HOME,
    ACTION_BACK
};

/* The top bar's places, a button's size and spacing from the left margin:
 * CLOSE, HOME and BACK over a page; SOS2, HOME and BACK on the Wi-Fi screen;
 * SOS2, WI-FI and REMOTE on the desktop. HOME and BACK show on every device,
 * whether or not it has Home and Back keys too (the Redmi 2's below its
 * display, a keyboard's), BACK on the right as on Samsung's navigation bar.
 * REMOTE is the remote desktop's switch (remote_desktop.h): while on, its
 * label is the password. A page's title follows the places, on the desktop
 * its status lines; the clock and the battery are at the right end
 * (STATUS_WIDTH). */
enum {
    HEADER_Y = (WEB_TOP - CONTROL_HEIGHT) / 2,
    CLOSE_X = DESKTOP_MARGIN,
    HOME_X = CLOSE_X + BUTTON_PITCH,
    BACK_X = HOME_X + BUTTON_PITCH,
    SOS2_X = CLOSE_X,
    WIFI_X = HOME_X,
    REMOTE_X = BACK_X,
    FILER_X = DESKTOP_MARGIN,
    UPDATER_X = FILER_X + BUTTON_PITCH
};

static bool in_button(unsigned x, unsigned left) { return x >= left && x < left + BUTTON_WIDTH; }

static int header_hit(unsigned x, unsigned y) {
    if (y < HEADER_Y || y >= HEADER_Y + CONTROL_HEIGHT) return -1;
    if (panel && !desktop_wifi_visible())
        return in_button(x, WIFI_X) ? ACTION_WIFI : in_button(x, REMOTE_X) ? ACTION_REMOTE : -1;
    if (!panel && in_button(x, CLOSE_X)) return ACTION_CLOSE;
    return in_button(x, HOME_X) ? ACTION_HOME : in_button(x, BACK_X) ? ACTION_BACK : -1;
}

/* The address field spans the width but for Open. It never moves. */
static unsigned address_width(void) { return screen_width - 2 * DESKTOP_MARGIN - BUTTON_PITCH; }

static unsigned address_chars(void) { return (address_width() - 16) / 12; }

static unsigned open_x(void) { return DESKTOP_MARGIN + address_width() + DESKTOP_GAP; }

/* The dock, on a band of its own along the bottom: the apps' square
 * buttons from the left margin, as many to a row as the width takes (ten at
 * 16:9). Above the band, from the same margin, the system programs'
 * buttons, FILER and UPDATER, named as the programs are; without apps there
 * is no band and they are the bottom row. */
static unsigned dock_columns(void) {
    return (screen_width - 2 * DESKTOP_MARGIN + DESKTOP_GAP) / APP_PITCH;
}

static unsigned launcher_rows(void) {
    unsigned count = apps_count(), columns = dock_columns();
    return count ? (count + columns - 1) / columns : 0;
}

static unsigned launcher_top(void) {
    unsigned rows = launcher_rows();
    return rows ? SCREEN_HEIGHT + DESKTOP_GAP - DESKTOP_SPACE - rows * APP_PITCH : SCREEN_HEIGHT;
}

static unsigned band_top(void) {
    return launcher_rows() ? launcher_top() - DESKTOP_SPACE : SCREEN_HEIGHT;
}

static unsigned system_top(void) { return band_top() - DESKTOP_SPACE - CONTROL_HEIGHT; }

/* The cards end a group's space above the system programs' buttons. */
static unsigned list_bottom(void) { return system_top() - DESKTOP_SPACE; }

static unsigned list_rows(void) {
    unsigned bottom = list_bottom();
    return bottom + DESKTOP_GAP > LIST_TOP ? (bottom + DESKTOP_GAP - LIST_TOP) / CARD_PITCH : 0;
}

static int launcher_hit(unsigned x, unsigned y) {
    unsigned top = launcher_top(), columns = dock_columns();
    if (y < top || x < DESKTOP_MARGIN) return -1;
    x -= DESKTOP_MARGIN;
    y -= top;
    if (x % APP_PITCH >= APP_BUTTON || y % APP_PITCH >= APP_BUTTON || x / APP_PITCH >= columns)
        return -1;
    unsigned index = y / APP_PITCH * columns + x / APP_PITCH;
    return index < apps_count() ? (int)index : -1;
}

static void damage_key(int id) {
    if (id >= 0 && id < 64) keyboard_damage |= UINT64_C(1) << id;
}

/* A point on the screen in the desktop's coordinates: on a turned panel, its
 * row is the desktop's column and its column, from the right, the desktop's
 * row (include/graphics.h). Past an edge it lies past the desktop's. */
static struct pointer_event logical_pointer(const struct pointer_event *point) {
    struct pointer_event result = *point;
    if (display) {
        uint32_t x = point->x, y = point->y;
        if (display->turned) {
            x = point->y;
            y = point->x < display->width ? display->width - 1 - point->x : UINT32_MAX;
        }
        uint32_t width = gfx_width(display), height = gfx_height(display);
        result.x = x >= width ? screen_width : (uint32_t)((uint64_t)x * screen_width / width);
        result.y =
            y >= height ? SCREEN_HEIGHT : (uint32_t)((uint64_t)y * SCREEN_HEIGHT / height);
    }
    return result;
}

static void forget_keys(unsigned slot) {
    for (unsigned i = 0; i < 256; ++i)
        if (key_owners[i] == (int)slot) key_owners[i] = -1;
}

static struct user_input_event focus_event(unsigned slot, unsigned type) {
    return (struct user_input_event){.type = type,
                                     .flags = focused == (int)slot ? INPUT_FOCUSED : 0,
                                     .modifiers = focused == (int)slot ? current_modifiers : 0,
                                     .x = screen_width,
                                     .y = page(slot)->viewport};
}

static void enqueue(unsigned slot, struct user_input_event event) {
    struct page *p = page(slot);
    if (!p) return;
    if (p->count == EVENT_COUNT) {
        /* Lost releases cannot leave a drag, modifier or key held. Drop stale
         * input and explicitly reset WebKit instead of synthesizing a click. */
        p->head = 0;
        p->count = 1;
        forget_keys(slot);
        if (pointer_owner == (int)slot) pointer_owner = -1;
        if (focused == (int)slot) {
            screen_keyboard_cancel(&keyboard, 0, 0);
            dirty = true;
        }
        p->events[0] = focus_event(slot, INPUT_RESET);
        return;
    }
    /* Pure motion can replace pure motion, never a button/key transition. */
    if (p->count && event.type == INPUT_POINTER && !event.code && !(event.flags & INPUT_CANCEL)) {
        unsigned at = (p->head + p->count - 1) % EVENT_COUNT;
        if (p->events[at].type == INPUT_POINTER && !p->events[at].code &&
            p->events[at].flags == event.flags && p->events[at].modifiers == event.modifiers) {
            p->events[at] = event;
            return;
        }
    }
    p->events[(p->head + p->count++) % EVENT_COUNT] = event;
}

static void set_focus(int next) {
    if (next >= 0 && !page((unsigned)next)) next = -1;
    if (focused == next) return;
    soft_cancel();
    keyboard.shift = false;
    pointer_owner = -1;
    int old = focused;
    focused = next;
    if (old >= 0) {
        page(old)->count = page(old)->head = 0;
        forget_keys(old);
        enqueue(old, focus_event(old, INPUT_FOCUS));
    }
    if (next >= 0) {
        page(next)->count = page(next)->head = 0;
        forget_keys(next);
        enqueue(next, focus_event(next, INPUT_FOCUS));
    }
    update_keyboard();
}

static void soft_emit(void *context, const struct user_input_event *key, char text) {
    (void)context;
    if (key->flags & INPUT_DOWN) {
        if (!(key->flags & INPUT_REPEAT))
            soft_owner = desktop_wifi_editing() ? -3 : address_edit ? -2 : focused;
        if (soft_owner == -3) {
            if (desktop_wifi_visible()) desktop_wifi_key(key, text);
            update_keyboard();
            return;
        }
        if (soft_owner == -2) {
            if (address_edit) address_key(key, text);
            return;
        }
        if (soft_owner != focused) return;
    } else {
        int owner = soft_owner;
        soft_owner = -1;
        /* Enter can open a new renderer while dispatching this same soft key.
         * Its release still belongs to the address editor, never the new page. */
        if (owner < 0 || owner != focused) return;
    }
    if (focused < 0) return;
    struct user_input_event event = *key;
    event.modifiers |= current_modifiers;
    enqueue(focused, event);
}

static void soft_cancel(void) {
    int before = keyboard.pressed;
    screen_keyboard_cancel(&keyboard, soft_emit, 0);
    if (before != keyboard.pressed) damage_key(before);
}

static void update_keyboard(void) {
    bool visible = desktop_wifi_editing() || address_edit ||
                   (!panel && focused == (int)selected && focused >= 0 && page(selected) &&
                    page(selected)->keyboard_wanted);
    if (visible != keyboard.visible) {
        screen_keyboard_show(&keyboard, visible, soft_emit, 0);
        dirty = true;
    }
    for (struct page *p = pages; p; p = p->next) {
        unsigned slot = p->slot;
        /* The desktop's own editors use the keyboard over the panel; never
         * resize the hidden selected page for them. */
        unsigned height = visible && !panel && selected == slot
                              ? screen_keyboard_top(&keyboard) - WEB_TOP
                              : WEB_HEIGHT;
        if (p->viewport != height) {
            p->viewport = height;
            enqueue(slot, (struct user_input_event){
                              .type = INPUT_VIEWPORT, .x = screen_width, .y = height});
        }
    }
}

int32_t page_host_input_method(unsigned slot, unsigned enabled) {
    struct page *p = page(slot);
    if (enabled > 1) return USER_EINVAL;
    if (!display || !p) return USER_ENODEV;
    p->keyboard_wanted = enabled != 0;
    update_keyboard();
    return 0;
}

int32_t page_host_back_key(unsigned slot, unsigned enabled) {
    struct page *p = page(slot);
    if (enabled > 1) return USER_EINVAL;
    if (!display || !p) return USER_ENODEV;
    p->back_key = enabled != 0;
    return 0;
}

int32_t page_host_haptic_tap(unsigned slot) {
    struct page *p = page(slot);
    if (!display || !p) return USER_ENODEV;
    if (!screen_active || !p->taps || time_us() >= p->tap_until) return USER_EAGAIN;
    --p->taps;
    haptics_tap();
    return 0;
}

static bool soft_input(const struct pointer_event *event) {
    struct screen_keyboard before = keyboard;
    bool consumed = screen_keyboard_handle(&keyboard, event, time_us(), soft_emit, 0);
    /* A finger landing on a key; a held Backspace repeats without one. */
    if (keyboard.pressed >= 0 && keyboard.pressed != before.pressed) haptics_tap();
    if (before.visible && !keyboard.visible) {
        address_edit = false;
        desktop_wifi_hide_keyboard();
        if (page(selected)) page(selected)->keyboard_wanted = false;
        update_keyboard();
    }
    if (before.visible != keyboard.visible) dirty = true;
    if (before.shift != keyboard.shift || before.symbols != keyboard.symbols)
        keyboard_damage = UINT64_MAX;
    else if (before.pressed != keyboard.pressed) {
        damage_key(before.pressed);
        damage_key(keyboard.pressed);
    }
    return consumed;
}

static void cancel_pointer(unsigned slot) {
    /* Only a gesture this page owns needs cancelling. Unowned cancels (e.g.
     * hovering the header) would fill the queue and reset click counting. */
    if (pointer_owner != (int)slot) return;
    pointer_owner = -1;
    enqueue(slot, (struct user_input_event){.type = INPUT_POINTER,
                                            .flags = INPUT_CANCEL,
                                            .modifiers = current_modifiers});
}

void page_host_init(struct framebuffer *screen) {
    while (pages) {
        struct page *next = pages->next;
        vm_cpu_free(pages, page_pages());
        pages = next;
    }
    display = screen;
    screen_width = display_screen_width(gfx_width(screen), gfx_height(screen));
    composition = (struct framebuffer){.pixels = composition_pixels,
                                       .width = screen_width,
                                       .height = SCREEN_HEIGHT,
                                       .stride = screen_width * 4,
                                       .format = PIXEL_XRGB8888};
    remote_desktop_init(&composition);
    selected = UINT32_MAX;
    current_modifiers = 0;
    dirty = true;
    pressed = false;
    address_damage = frame_presented = false;
    keyboard_damage = 0;
    widget_count = 0;
    composed_view = UINT32_MAX;
    screen_active = true;
    web_damage.right = web_damage.bottom = 0;
    web_pass.next = web_pass.bottom = 0;
    entropy_message[0] = device_message[DEVICE_TOUCH][0] = device_message[DEVICE_USB][0] =
        device_message[DEVICE_USB_HOST][0] = 0;
    address[0] = 0;
    address_length = address_cursor = address_offset = page_offset = 0;
    list_dragging = false;
    toolbar_press = pointer_owner = soft_owner = focused = -1;
    memset(key_owners, 0xff, sizeof(key_owners));
    screen_keyboard_init(&keyboard, screen_width, SCREEN_HEIGHT);
    panel = true;
    address_edit = address_all = false;
    panel_press = -1;
    browser_message = 0;
    status_minute = UINT64_MAX;
    status_battery = (struct battery_view){0};
    status_next = 0;
    desktop_wifi_close();
    desktop_wifi_network_status(0);
}

/* A parked page starts again at the address it last showed. */
static bool resume(struct page *p) {
    int32_t result = process_web_resume(p->slot);
    if (result < 0) {
        browser_message = result == USER_ENODEV ? "BROWSER SERVICES UNAVAILABLE"
                                                : "NOT ENOUGH MEMORY TO OPEN PAGE";
        dirty = true;
        return false;
    }
    p->command = (struct user_browser_command){.action = BROWSER_NAVIGATE};
    strcpy(p->command.url, p->browser.url);
    return true;
}

static bool page_host_select(unsigned slot) {
    struct page *p = page(slot);
    if (!p || (p->parked && !resume(p))) return false;
    set_focus(-1);
    selected = slot;
    browser_panel(false);
    return true;
}

static int page_hit(unsigned x, unsigned y) {
    int at = page_host_card_at(x, y, LIST_TOP);
    if (at < 0 || (unsigned)at / page_host_card_columns() >= list_rows()) return -1;
    unsigned index = page_offset * page_host_card_columns() + (unsigned)at;
    for (struct page *p = pages; p; p = p->next)
        if (!p->app && !index--) return (int)p->slot;
    return -1;
}

static bool desktop_pointer(const struct pointer_event *event);
static void desktop_wheel(const struct pointer_event *point, int32_t dx, int32_t dy);

bool page_host_input(const struct pointer_event *event) {
    if (!display || !event) return false;
    struct pointer_event logical = logical_pointer(event);
    return desktop_pointer(&logical);
}

void page_host_remote_pointer(const struct pointer_event *point, int32_t wheel) {
    if (!display || !screen_active) return;
    (void)desktop_pointer(point);
    if (wheel) desktop_wheel(point, 0, wheel);
}

void page_host_remote_key(const struct user_input_event *event) {
    /* A release always: the page saw the key go down. */
    if (screen_active || !(event->flags & INPUT_DOWN)) page_host_keyboard(event);
}

/* The pointer at a point of the desktop. */
static bool desktop_pointer(const struct pointer_event *event) {
    bool release = pressed && !event->down && !event->cancelled,
         press = !pressed && event->down && !event->cancelled;
    int toolbar = header_hit(event->x, event->y);
    if (press) {
        toolbar_press = toolbar;
        /* CLOSE takes the page's focus at once and HOME on release; BACK
         * leaves it with the page, as the Back key does. */
        if (toolbar == ACTION_CLOSE) set_focus(-1);
        if (toolbar >= 0) haptics_tap();
    }
    pressed = event->down && !event->cancelled;
    if (soft_input(event)) {
        if (pointer_owner >= 0) cancel_pointer((unsigned)pointer_owner);
        return true;
    }
    if (event->cancelled) {
        desktop_wifi_pointer(event, false, false);
        toolbar_press = panel_press = -1;
        list_dragging = false;
        cancel_pointer(selected);
        return true;
    }
    if (panel) {
        if (toolbar_press >= 0) { /* begun on a top-bar button: stays in the top bar */
            if (release && toolbar == toolbar_press) browser_action((unsigned)toolbar);
            if (!event->down) toolbar_press = -1;
            return true;
        }
        if (desktop_wifi_visible()) {
            desktop_wifi_pointer(event, press, release);
            update_keyboard();
            return true;
        }
        int hit = launcher_hit(event->x, event->y);
        if (hit >= 0) hit += ACTION_APP;
        else if (event->y >= system_top() && event->y < system_top() + CONTROL_HEIGHT) {
            if (in_button(event->x, FILER_X)) hit = ACTION_FILER;
            else if (in_button(event->x, UPDATER_X)) hit = ACTION_UPDATER;
        } else if (event->y >= ADDRESS_Y && event->y < ADDRESS_Y + CONTROL_HEIGHT) {
            if (event->x >= DESKTOP_MARGIN && event->x < DESKTOP_MARGIN + address_width())
                hit = ACTION_ADDRESS;
            else if (in_button(event->x, open_x())) hit = ACTION_OPEN;
        } else {
            int slot = page_hit(event->x, event->y);
            if (slot >= 0) hit = ACTION_PAGE + slot;
        }
        if (press) {
            panel_press = hit;
            pressed_app =
                hit >= ACTION_APP && hit < ACTION_PAGE ? app_at((unsigned)(hit - ACTION_APP)) : 0;
            if (hit >= 0 && hit != ACTION_ADDRESS) haptics_tap(); /* a button, not the field */
            list_dragging = event->y >= LIST_TOP && event->y < list_bottom();
            list_drag_y = (int)event->y;
            list_drag_offset = page_offset;
        }
        if (list_dragging && (event->down || release)) {
            int dy = list_drag_y - (int)event->y;
            if (dy > 12 || dy < -12) {
                panel_press = -1;
                scroll_pages((int)list_drag_offset + dy / CARD_PITCH);
            }
        }
        if (event->down && hit != panel_press) panel_press = -1;
        if (hit >= ACTION_APP && hit < ACTION_PAGE &&
            app_at((unsigned)(hit - ACTION_APP)) != pressed_app)
            panel_press = -1;
        if (release && hit >= 0 && hit == panel_press) browser_action((unsigned)hit);
        if (!event->down) {
            panel_press = -1;
            list_dragging = false;
        }
        return true;
    }
    struct page *p = page(selected);
    if (!p) {
        browser_panel(true);
        return true;
    }
    if (event->x >= screen_width || event->y < WEB_TOP || event->y >= WEB_TOP + p->viewport) {
        cancel_pointer(selected);
        if (release && toolbar >= 0 && toolbar == toolbar_press) browser_action((unsigned)toolbar);
        if (!event->down) toolbar_press = -1;
        return true;
    }
    if (release) toolbar_press = -1;
    if (press) {
        set_focus(selected);
        pointer_owner = (int)selected;
        uint64_t now = time_us();
        if (now >= p->tap_until) p->taps = 0;
        if (p->taps < TAP_CREDITS) ++p->taps;
        p->tap_until = now + TAP_WINDOW_US;
    }
    /* A drag cannot migrate out of trusted controls or another page. */
    if ((event->down || release) && pointer_owner != (int)selected) return true;
    enqueue(selected, (struct user_input_event){.type = INPUT_POINTER,
                                                .flags = event->down ? INPUT_DOWN : 0,
                                                .modifiers = current_modifiers,
                                                .code = press     ? 1u
                                                        : release ? 2u
                                                                  : 0u,
                                                .x = event->x,
                                                .y = event->y - WEB_TOP});
    if (release) pointer_owner = -1;
    return true;
}

void page_host_wheel(const struct pointer_event *point, int32_t dx, int32_t dy) {
    if (!display || !point) return;
    struct pointer_event logical = logical_pointer(point);
    desktop_wheel(&logical, dx, dy);
}

static void desktop_wheel(const struct pointer_event *point, int32_t dx, int32_t dy) {
    if (panel) {
        if (!desktop_wifi_visible() && !address_edit && dy)
            scroll_pages((int)page_offset + (dy < 0 ? 1 : -1));
        return;
    }
    if (!page(selected)) return;
    if (point->cancelled || (!dx && !dy) || point->x >= screen_width || point->y < WEB_TOP ||
        point->y >= WEB_TOP + page(selected)->viewport)
        return;
    enqueue(selected, (struct user_input_event){.type = INPUT_WHEEL,
                                                .modifiers = current_modifiers,
                                                .x = point->x,
                                                .y = point->y - WEB_TOP,
                                                .delta_x = dx,
                                                .delta_y = dy});
}

void page_host_back(void) {
    if (!display) return;
    if (desktop_wifi_visible()) {
        desktop_wifi_back();
        update_keyboard();
        return;
    }
    if (panel) return;
    struct page *p = page(selected);
    if (p && p->back_key) {
        struct user_input_event key = {
            .type = INPUT_KEY, .flags = INPUT_DOWN, .modifiers = current_modifiers, .code = 158};
        enqueue(selected, key);
        key.flags = 0;
        enqueue(selected, key);
        return;
    }
    if (!p || p->app || p->command.action || !(p->browser.flags & BROWSER_CAN_GO_BACK)) return;
    p->command = (struct user_browser_command){.action = BROWSER_BACK};
    p->keyboard_wanted = false;
    update_keyboard();
    set_focus((int)selected);
}

void page_host_home(void) {
    if (display) browser_panel(true);
}

void page_host_keyboard(const struct user_input_event *event) {
    if (!display || !event) return;
    if (event->type == INPUT_RESET) {
        soft_cancel();
        pointer_owner = -1;
        dirty = true;
        current_modifiers = 0;
        memset(key_owners, 0xff, sizeof(key_owners));
        for (struct page *p = pages; p; p = p->next) {
            p->count = p->head = 0;
            enqueue(p->slot, focus_event(p->slot, INPUT_RESET));
        }
        return;
    }
    if (event->type != INPUT_KEY || event->code >= 256) return;
    current_modifiers = event->modifiers;
    /* Shortcuts take only a fresh press, which then belongs to no page: its
     * repeats and release go nowhere. Keys pressed before a modifier keep
     * their owner, so a page still sees the release of a key it saw go down. */
    bool press = (event->flags & (INPUT_DOWN | INPUT_REPEAT)) == INPUT_DOWN,
         ctrl = event->modifiers & INPUT_CTRL;
    /* QEMU has no phone Home or Back key: a keyboard's Home page and Back
     * keys, or Alt+Home and Alt+Left. */
    bool alt = event->modifiers & INPUT_ALT,
         back = press && (event->code == 158 || (event->code == 105 && alt));
    if (press && (event->code == 172 || (event->code == 102 && alt))) {
        key_owners[event->code] = -1;
        page_host_home();
        return;
    }
    /* A keyboard's Volume Down and Up (PCs, QEMU), a step a press and a
     * repeat, as the devices' buttons step theirs. */
    if ((event->code == 114 || event->code == 115) && (event->flags & INPUT_DOWN)) {
        key_owners[event->code] = -1;
        page_host_volume(audio_volume_step(event->code == 115 ? 1 : -1), AUDIO_VOLUME_STEPS, false);
        return;
    }
    if (desktop_wifi_visible()) {
        if (back) {
            key_owners[event->code] = -1;
            page_host_back();
            return;
        }
        desktop_wifi_key(event, 0);
        update_keyboard();
        return;
    }
    if (press && ctrl && event->code == 38) {
        key_owners[event->code] = -1;
        browser_panel(true);
        browser_action(ACTION_ADDRESS);
        return;
    }
    if (press && ctrl && event->code == 17) {
        key_owners[event->code] = -1;
        browser_action(ACTION_CLOSE);
        return;
    }
    if (panel) {
        address_key(event, 0);
        return;
    }
    if (back) {
        key_owners[event->code] = -1;
        page_host_back();
        return;
    }
    if (press && ctrl && event->code == 15) {
        key_owners[event->code] = -1;
        struct page *p = page(selected);
        if (p) page_host_select(p->next ? p->next->slot : pages->slot);
        return;
    }
    if (event->flags & INPUT_DOWN) {
        if (!(event->flags & INPUT_REPEAT)) key_owners[event->code] = focused;
        if (focused >= 0 && key_owners[event->code] == focused) enqueue(focused, *event);
    } else {
        if (focused >= 0 && key_owners[event->code] == focused) enqueue(focused, *event);
        key_owners[event->code] = -1;
    }
}

int32_t page_host_present(unsigned slot, const struct vm_space *space, user_ptr address,
                          uint32_t bytes) {
    if (bytes != screen_width * WEB_HEIGHT * 4) return USER_EINVAL;
    struct user_present_damage damage = {address, 0, 0, screen_width, WEB_HEIGHT};
    return page_host_present_damage(slot, space, &damage);
}

unsigned page_host_surface_width(void) { return screen_width; }

unsigned page_host_surface_state(unsigned slot) {
    return (display && screen_active && page(slot) && slot == selected && !panel
                ? USER_SURFACE_VISIBLE
                : 0) |
           (display_gpu_frames() && !remote_desktop_viewing() ? USER_SURFACE_GPU_FRAMES : 0);
}

void page_host_screen_active(bool active) {
    screen_active = active;
    if (active) dirty = true;
}

int32_t page_host_present_damage(unsigned slot, const struct vm_space *space,
                                 const struct user_present_damage *d) {
    if (!d) return USER_EINVAL;
    struct user_present_frame frame = {
        .pixels = d->pixels, .count = 1, .damage = {{d->x, d->y, d->width, d->height}}};
    return page_host_present_frame(slot, space, &frame);
}

static void page_damage(struct user_pixel_rect r) {
    if (!web_damage.right) web_damage.left = r.x, web_damage.top = r.y;
    if (r.x < web_damage.left) web_damage.left = r.x;
    if (r.y < web_damage.top) web_damage.top = r.y;
    if (r.x + r.width > web_damage.right) web_damage.right = r.x + r.width;
    if (r.y + r.height > web_damage.bottom) web_damage.bottom = r.y + r.height;
}

int32_t page_host_gpu_frame_check(unsigned slot, const struct user_pixel_rect *rects,
                                  unsigned count) {
    struct page *p = page(slot);
    if (!display || !p || !count || count > USER_FRAME_RECTS) return USER_EINVAL;
    for (unsigned i = 0; i < count; ++i)
        if (!pixel_rect_valid(rects[i], screen_width)) return USER_EINVAL;
    if (!p->ready && (count != 1 || rects[0].x || rects[0].y || rects[0].width != screen_width ||
                      rects[0].height != WEB_HEIGHT))
        return USER_EINVAL;
    return 0;
}

void page_host_gpu_frame(unsigned slot, const struct user_pixel_rect *rects, unsigned count) {
    struct page *p = page(slot);
    /* A present that yielded may finish after its page was parked. */
    if (!p || p->parked) return;
    p->ready = true;
    p->gpu_frames = true;
    for (unsigned i = 0; i < count; ++i) {
        struct user_pixel_rect r = rects[i];
        display_page_changed(slot, r.x, r.y, r.width, r.height);
        if (slot == selected && !panel) page_damage(r);
    }
}

int32_t page_host_present_frame(unsigned slot, const struct vm_space *space,
                                const struct user_present_frame *f) {
    struct page *p = page(slot);
    if (!display || !p || !f || f->count > USER_FRAME_RECTS) return USER_EINVAL;
    const struct user_pixel_scroll *s = &f->scroll;
    bool scrolling = s->rect.width != 0;
    if (scrolling ? !pixel_scroll_valid(s, screen_width)
                  : (s->rect.x || s->rect.y || s->rect.height || s->dx || s->dy))
        return USER_EINVAL;
    for (unsigned i = 0; i < f->count; ++i)
        if (!pixel_rect_valid(f->damage[i], screen_width)) return USER_EINVAL;
    if ((!p->ready || p->gpu_frames) &&
        (scrolling || f->count != 1 || f->damage[0].x || f->damage[0].y ||
         f->damage[0].width != screen_width || f->damage[0].height != WEB_HEIGHT))
        return USER_EINVAL;
    /* All rows of all patches must be readable before even the retained scroll
     * is applied. VM operations and this copy are serialized on the boot CPU. */
    for (unsigned i = 0; i < f->count; ++i) {
        struct user_pixel_rect r = f->damage[i];
        uint32_t end = ((r.y + r.height - 1) * screen_width + r.x + r.width) * 4;
        if (f->pixels > (user_ptr)-1 - (end - 1)) return USER_EFAULT;
        for (unsigned y = r.y; y < r.y + r.height; ++y)
            if (!vm_accessible(space, f->pixels + (y * screen_width + r.x) * 4, r.width * 4,
                               VM_READ))
                return USER_EFAULT;
    }
    if (scrolling) {
        struct user_pixel_rect src, dst;
        pixel_scroll_boxes(s, &src, &dst);
        if (dst.width == screen_width) {
            memmove(p->pixels + dst.y * screen_width, p->pixels + src.y * screen_width,
                    (size_t)dst.height * screen_width * sizeof(*p->pixels));
        } else
            for (unsigned i = 0; i < dst.height; ++i) {
                unsigned row = s->dy > 0 ? dst.height - 1 - i : i;
                uint32_t *out = p->pixels + (dst.y + row) * screen_width + dst.x;
                const uint32_t *in = p->pixels + (src.y + row) * screen_width + src.x;
                memmove(out, in, dst.width * sizeof(*out));
            }
    }
    for (unsigned i = 0; i < f->count; ++i) {
        struct user_pixel_rect r = f->damage[i];
        for (unsigned y = r.y; y < r.y + r.height; ++y)
            if (!vm_copy_from_user(space, p->pixels + y * screen_width + r.x,
                                   f->pixels + (y * screen_width + r.x) * 4, r.width * 4))
                return USER_EFAULT;
    }
    p->ready = true;
    if (p->gpu_frames) {
        p->gpu_frames = false;
        display_page_cpu_frames(slot);
    }
    /* The page the composition shows: its hints wait for page_host_render. */
    bool composed = slot == selected && !panel;
    if (composed) presented_us = time_us();
    if (scrolling) {
        if (composed) {
            hint(slot, s, 0);
            page_damage(s->rect);
        } else display_page_scroll(slot, s);
    }
    for (unsigned i = 0; i < f->count; ++i) {
        struct user_pixel_rect r = f->damage[i];
        if (composed) {
            hint(slot, 0, &r);
            page_damage(r);
        } else display_page_changed(slot, r.x, r.y, r.width, r.height);
    }
    return 0;
}

bool page_host_next(unsigned slot, struct user_input_event *event) {
    struct page *p = page(slot);
    if (!p || !event || !p->count) return false;
    *event = p->events[p->head];
    p->head = (p->head + 1) % EVENT_COUNT;
    --p->count;
    return true;
}

void page_host_closed(unsigned slot) {
    struct page **link = &pages;
    while (*link && (*link)->slot != slot) link = &(*link)->next;
    if (!*link) return;
    if (slot == boot_slot) {
        boot_slot = UINT32_MAX;
        boot_url_due = true;
    }
    if (focused == (int)slot) set_focus(-1);
    struct page *p = *link;
    *link = p->next;
    view_closed(slot);
    if (composed_view == slot) composed_view = UINT32_MAX;
    forget_keys(slot);
    if (pointer_owner == (int)slot) pointer_owner = -1;
    if (selected == slot) {
        selected = UINT32_MAX;
        browser_panel(true);
    }
    vm_cpu_free(p, page_pages());
    scroll_pages((int)page_offset);
    dirty = true;
    update_keyboard();
}

/* Pages share one pool of memory, and a page whose allocation fails stops,
 * most often the one in use, as it is the one asking. So below PARK_BELOW
 * free pages the web page shown least recently, a silent one first, never
 * the one on screen nor an app, gives its memory back: its process ends,
 * and its entry stays in the list, starting it again at its address when
 * opened. A page that published no address (one too long to keep) would
 * come back blank, so it stays. One at a time, and none while a stopped
 * process's memory is still coming back. */
#define PARK_BELOW (64u * 1024 * 1024 / PAGE_SIZE)

static void park_for_memory(void) {
    struct page *on_screen = page(selected);
    if (on_screen) on_screen->shown = loop_time_us();
    if (pages_available() >= PARK_BELOW || process_reclaiming()) return;
    struct page *oldest = 0, *quiet = 0;
    for (struct page *p = pages; p; p = p->next) {
        if (p->app || p->parked || p == on_screen || !p->browser.url[0]) continue;
        if (!oldest || p->shown < oldest->shown) oldest = p;
        if (!process_playing(p->slot) && (!quiet || p->shown < quiet->shown)) quiet = p;
    }
    if (quiet) oldest = quiet;
    if (!oldest || process_web_park(oldest->slot) < 0) return;
    unsigned slot = oldest->slot;
    if (focused == (int)slot) set_focus(-1);
    view_closed(slot);
    if (composed_view == slot) composed_view = UINT32_MAX;
    forget_keys(slot);
    if (pointer_owner == (int)slot) pointer_owner = -1;
    oldest->parked = true;
    oldest->ready = false;
    dirty = true;
}

bool page_host_opened(unsigned slot, const struct app *app) {
    struct page *p = page(slot);
    if (!p) {
        /* These retained pixels are CPU-only. Display drivers copy their own
         * immutable DMA snapshots before submitting work. */
        p = vm_cpu_alloc(page_pages());
        if (!p) return false;
        p->slot = slot;
        p->viewport = WEB_HEIGHT;
        struct page **link = &pages;
        while (*link && (*link)->slot < slot) link = &(*link)->next;
        p->next = *link;
        *link = p;
    }
    view_closed(slot); /* A new process lifetime must not reuse old pixels. */
    if (composed_view == slot) composed_view = UINT32_MAX;
    p->app = app;
    p->ready = p->parked = p->gpu_frames = false;
    p->shown = loop_time_us();
    p->head = p->count = 0;
    p->keyboard_wanted = p->back_key = false;
    p->taps = 0;
    p->tap_until = 0;
    p->browser.flags = 0;
    enqueue(slot, focus_event(slot, INPUT_FOCUS));
    update_keyboard();
    dirty = true;
    return true;
}

void page_host_start_failed(unsigned slot) {
    const struct app *app = page(slot) ? page(slot)->app : 0;
    if (slot == boot_slot) {
        boot_slot = UINT32_MAX;
        boot_url_retry_at = loop_time_us() + 1000000;
    }
    page_host_closed(slot);
    browser_message = !app                 ? "UNABLE TO START PAGE / CHECK AVAILABLE MEMORY"
                      : app == apps_filer() ? "UNABLE TO START FILER / CHECK AVAILABLE MEMORY"
                      : app->system         ? "UNABLE TO START UPDATER / CHECK AVAILABLE MEMORY"
                                            : "UNABLE TO START APP / CHECK AVAILABLE MEMORY";
    dirty = true;
}

void page_host_redraw(void) { dirty = true; }

void page_host_redraw_region(unsigned x, unsigned y, unsigned width, unsigned height,
                             void (*paint)(struct framebuffer *, unsigned, unsigned)) {
    if (!paint || !width || !height || x >= screen_width || y >= SCREEN_HEIGHT ||
        width > screen_width - x || height > SCREEN_HEIGHT - y)
        return;
    for (unsigned i = 0; i < widget_count; ++i) {
        const struct widget_damage *d = &widget_damage[i];
        if (d->paint == paint && d->x == x && d->y == y && d->width == width && d->height == height)
            return;
    }
    if (widget_count == sizeof(widget_damage) / sizeof(widget_damage[0])) {
        dirty = true;
        return;
    }
    widget_damage[widget_count++] = (struct widget_damage){x, y, width, height, paint};
}

void page_host_open_at_boot(const char *args) {
    char text[BROWSER_URL_MAX + 1];
    if (boot_argument_copy(args, "sos2.open=", text, sizeof(text)) &&
        !navigate_address(text, boot_url))
        panic("invalid sos2.open boot argument");
}

void page_host_network_status(const char *message) {
    desktop_wifi_network_status(message);
    if (message && boot_url[0] && !boot_url_opened) boot_url_due = true;
}

void page_host_device_status(bool entropy, bool storage, bool session) {
    entropy_ready = entropy;
    storage_ready = storage;
    storage_session = session;
    dirty = true;
}

void page_host_clock_status(void) {
    status_next = 0;
    status_tick();
}

static void device_status(unsigned device, const char *prefix, const char *error) {
    char text[sizeof(device_message[0])] = {0};
    if (error) {
        unsigned n = 0;
        for (; prefix[n]; ++n) text[n] = prefix[n];
        for (const char *e = error; *e && n < sizeof(text) - 1; ++e) text[n++] = *e;
    }
    if (strcmp(text, device_message[device])) {
        memcpy(device_message[device], text, sizeof(text));
        dirty = true;
    }
}

void page_host_touch_status(const char *error) {
    device_status(DEVICE_TOUCH, "TOUCH UNAVAILABLE: ", error);
}

void page_host_usb_status(const char *error) {
    device_status(DEVICE_USB, "USB UNAVAILABLE: ", error);
}

void page_host_usb_device_status(const char *error) {
    device_status(DEVICE_USB_HOST, "USB DEVICE UNAVAILABLE: ", error);
}

void page_host_entropy_status(bool ready, const char *error) {
    char text[sizeof(entropy_message)] = {0};
    unsigned n = 0;
    if (!ready && error)
        while (n < sizeof(text) - 1 && error[n]) {
            text[n] = error[n];
            ++n;
        }
    if (entropy_ready != ready || strcmp(text, entropy_message)) {
        entropy_ready = ready;
        memcpy(entropy_message, text, sizeof(text));
        dirty = true;
    }
}

bool page_host_browser_command(unsigned slot, struct user_browser_command *out) {
    struct page *p = page(slot);
    if (!p || !out || !p->command.action) return false;
    *out = p->command;
    p->command.action = 0;
    return true;
}

int32_t page_host_browser_state(unsigned slot, const struct user_browser_state *state) {
    struct page *p = page(slot);
    if (!display || !p) return USER_ENODEV;
    if (!state || state->flags & ~BROWSER_CAN_GO_BACK ||
        !memchr(state->url, 0, sizeof(state->url)) ||
        !memchr(state->title, 0, sizeof(state->title)))
        return USER_EINVAL;
    for (const char *p = state->url; *p; ++p)
        if ((unsigned char)*p < 32 || *p == 127) return USER_EINVAL;
    if (memcmp(&p->browser, state, sizeof(*state))) {
        p->browser = *state;
        for (char *text = p->browser.title; *text; ++text)
            if ((unsigned char)*text < 32 || *text == 127) *text = ' ';
        if (panel) dirty = true;
        else if (slot == selected && status_left() > title_left() + 8)
            page_host_redraw_region(title_left(), 0, title_right() - title_left(), WEB_TOP,
                                    title_render);
    }
    return 0;
}

static void browser_panel(bool open) {
    desktop_wifi_close();
    panel = open || !page(selected);
    address_edit = false;
    panel_press = toolbar_press = -1;
    browser_message = 0;
    if (panel) set_focus(-1);
    else set_focus((int)selected);
    update_keyboard();
    dirty = true;
}

static bool address_prefix(const char *text, const char *prefix, size_t length) {
    for (size_t i = 0; prefix[i]; ++i) {
        if (i >= length) return false;
        char c = text[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c + 'a' - 'A');
        if (c != prefix[i]) return false;
    }
    return true;
}

/* The page address text names, as the address field's Open takes it. */
static bool navigate_address(const char *text, char out[BROWSER_URL_MAX + 1]) {
    const char *start = text;
    while (*start == ' ') ++start;
    size_t length = strlen(start);
    while (length && start[length - 1] == ' ') --length;
    if (!length) return false;
    bool absolute =
        address_prefix(start, "https://", length) || address_prefix(start, "http://", length) ||
        (length == 11 && address_prefix(start, "about:", length) && !memcmp(start + 6, "blank", 5));
    unsigned prefix = absolute ? 0 : 8;
    if (length + prefix > BROWSER_URL_MAX) return false;
    for (size_t i = 0; i < length; ++i)
        if ((unsigned char)start[i] <= 32 || start[i] == 127) return false;
    if (!absolute) {
        /* An unsupported explicit scheme must never become executable content. */
        for (size_t i = 0; i + 2 < length; ++i)
            if (start[i] == ':' && start[i + 1] == '/' && start[i + 2] == '/') return false;
        if (*start != '[')
            for (size_t i = 0; i < length && start[i] != '/' && start[i] != '?' && start[i] != '#';
                 ++i)
                if (start[i] == ':') {
                    size_t port = i + 1;
                    unsigned value = 0;
                    if (port == length) return false;
                    for (; port < length && start[port] != '/' && start[port] != '?' &&
                           start[port] != '#';
                         ++port) {
                        if (start[port] < '0' || start[port] > '9') return false;
                        value = value * 10 + (start[port] - '0');
                        if (value > 65535) return false;
                    }
                    if (!value) return false;
                    break;
                }
        memcpy(out, "https://", 8);
    }
    memcpy(out + prefix, start, length);
    out[length + prefix] = 0;
    return true;
}

/* One instance each of an app, the updater and Filer: its button shows the
 * running one, or starts it in a new slot. */
static void open_app(const struct app *app) {
    for (struct page *p = pages; p; p = p->next)
        if (p->app == app) {
            page_host_select(p->slot);
            return;
        }
    int32_t slot = process_app_open(app);
    if (slot < 0) {
        bool memory = slot == USER_ENOMEM;
        if (app == apps_filer())
            browser_message = memory ? "NOT ENOUGH MEMORY TO OPEN FILER" : "FILER UNAVAILABLE";
        else if (app->system)
            browser_message = memory ? "NOT ENOUGH MEMORY TO OPEN UPDATER" : "UPDATER UNAVAILABLE";
        else browser_message = memory ? "NOT ENOUGH MEMORY TO OPEN APP" : "APP UNAVAILABLE";
        dirty = true;
        return;
    }
    page_host_select((unsigned)slot);
}

static void launch_app(unsigned index) {
    const struct app *app = app_at(index);
    if (app) open_app(app);
}

static void browser_action(unsigned action) {
    if (action >= ACTION_PAGE) {
        page_host_select(action - ACTION_PAGE);
        return;
    }
    if (action >= ACTION_APP) {
        launch_app(action - ACTION_APP);
        return;
    }
    if (action == ACTION_UPDATER || action == ACTION_FILER) {
        const struct app *program = action == ACTION_FILER ? apps_filer() : apps_updater();
        if (program) open_app(program);
        else {
            browser_message = action == ACTION_FILER ? "FILER UNAVAILABLE" : "UPDATER UNAVAILABLE";
            dirty = true;
        }
        return;
    }
    if (action == ACTION_REMOTE) {
        browser_message = remote_desktop_set(!remote_desktop_on())
                              ? 0
                              : "REMOTE NEEDS SECURE RANDOMNESS / TRY AGAIN SHORTLY";
        dirty = true;
        return;
    }
    if (action == ACTION_WIFI) {
        soft_cancel();
        address_edit = false;
        desktop_wifi_open();
        update_keyboard();
        dirty = true;
        return;
    }
    if (action == ACTION_ADDRESS) {
        address_edit = true;
        address_all = true;
        update_keyboard();
        address_damage = true;
        return;
    }
    if (action == ACTION_CLOSE) {
        if (!panel && page(selected)) (void)process_web_control(selected, false);
        return;
    }
    if (action == ACTION_HOME) {
        page_host_home();
        return;
    }
    if (action == ACTION_BACK) {
        page_host_back();
        return;
    }
    if (action != ACTION_OPEN) return;
    char target[BROWSER_URL_MAX + 1];
    if (!navigate_address(address, target)) {
        browser_message = "ENTER A VALID WEB ADDRESS";
        dirty = true;
        return;
    }
    open_url(target);
}

/* A new page for url, shown: its slot, or an error the status lines tell. */
static int32_t open_url(const char *url) {
    int32_t slot = process_web_open();
    if (slot < 0) {
        browser_message =
            slot == USER_ENODEV ? "BROWSER SERVICES UNAVAILABLE" : "NOT ENOUGH MEMORY TO OPEN PAGE";
        dirty = true;
        return slot;
    }
    struct page *p = page((unsigned)slot);
    p->command = (struct user_browser_command){.action = BROWSER_NAVIGATE};
    strcpy(p->command.url, url);
    strcpy(p->browser.url, url);
    p->browser.title[0] = 0;
    page_host_select((unsigned)slot);
    return slot;
}

static void address_key(const struct user_input_event *event, char text) {
    if (!(event->flags & INPUT_DOWN)) return;
    if (event->code == 1) {
        address_edit = false;
        update_keyboard();
        return;
    }
    if (!address_edit) return;
    if (event->code == 28 || event->code == 96) {
        browser_action(ACTION_OPEN);
        return;
    }
    if (event->code == 30 && (event->modifiers & INPUT_CTRL)) {
        address_all = true;
        address_damage = true;
        return;
    }
    if (event->code == 105 || event->code == 106 || event->code == 102 || event->code == 107) {
        if (event->code == 102) address_cursor = 0;
        else if (event->code == 107) address_cursor = address_length;
        else if (event->code == 105 && address_cursor) --address_cursor;
        else if (event->code == 106 && address_cursor < address_length) ++address_cursor;
        address_all = false;
        address_damage = true;
        return;
    }
    if (!text) text = screen_keyboard_text(event);
    if (event->code == 14 || event->code == 111 || (text >= 32 && text != 127)) {
        if (address_all) {
            address[0] = 0;
            address_length = address_cursor = 0;
            address_all = false;
        } else if (event->code == 14 && address_cursor) {
            memmove(address + address_cursor - 1, address + address_cursor,
                    address_length - address_cursor + 1);
            --address_cursor;
            --address_length;
        } else if (event->code == 111 && address_cursor < address_length) {
            memmove(address + address_cursor, address + address_cursor + 1,
                    address_length - address_cursor);
            --address_length;
        }
        if (text >= 32 && text != 127 && event->code != 14 && event->code != 111 &&
            address_length < BROWSER_URL_MAX) {
            memmove(address + address_cursor + 1, address + address_cursor,
                    address_length - address_cursor + 1);
            address[address_cursor++] = text;
            ++address_length;
        }
        address_damage = true;
        if (browser_message) {
            browser_message = 0;
            dirty = true;
        }
    }
}

/* The field stays light, as the rest of the desktop's light text is, edited
 * or not: a selection is a pale highlight behind the text, never behind an
 * empty field, and the dark text stays dark on it. */
void page_host_text_field(struct framebuffer *screen, unsigned x, unsigned y, unsigned width,
                          const char *text, bool selected, int cursor) {
    int left = (int)x + 8, top = (int)y + (CONTROL_HEIGHT - 16) / 2,
        shown = gfx_text_width(text, 2);
    gfx_rect(screen, (int)x, (int)y, (int)width, CONTROL_HEIGHT, 0xf1f5f6);
    if (selected && shown) gfx_rect(screen, left - 2, top - 4, shown + 4, 24, 0xb7eddf);
    gfx_text(screen, left, top, text, 2, 0x17232c);
    if ((!selected || !shown) && cursor >= 0)
        gfx_rect(screen, left + cursor * 12, top - 4, 2, 24, 0x17232c);
}

/* The address, scrolled to keep the cursor in view; selected and with a
 * cursor only while edited. */
static void address_render(struct framebuffer *screen) {
    unsigned shown = address_chars();
    if (address_cursor < address_offset) address_offset = address_cursor;
    if (address_cursor > address_offset + shown - 1) address_offset = address_cursor - (shown - 1);
    char line[WEB_WIDTH_MAX / 12 + 1];
    unsigned n = 0;
    while (n < shown && address_offset + n < address_length) {
        line[n] = address[address_offset + n];
        ++n;
    }
    line[n] = 0;
    page_host_text_field(screen, DESKTOP_MARGIN, ADDRESS_Y, address_width(), line,
                         address_edit && address_all,
                         address_edit ? (int)(address_cursor - address_offset) : -1);
}

void page_host_button(struct framebuffer *screen, unsigned x, unsigned y, unsigned width,
                      const char *text, bool marked) {
    gfx_rect(screen, (int)x, (int)y, (int)width, CONTROL_HEIGHT, 0x31515c);
    gfx_text(screen, (int)(x + (width - (unsigned)gfx_text_width(text, 2)) / 2),
             (int)y + (CONTROL_HEIGHT - 16) / 2, text, 2, 0xf1f5f6);
    if (marked)
        gfx_rect(screen, (int)(x + (width - 48) / 2), (int)y + CONTROL_HEIGHT - 4, 48, 3, 0x61e0bd);
}

void page_host_card(struct framebuffer *screen, unsigned x, unsigned y, unsigned width,
                    const char *title, const char *detail, bool dim) {
    gfx_rect(screen, (int)x, (int)y, (int)width, CARD_HEIGHT, dim ? 0x22363f : 0x31515c);
    gfx_text_within(screen, (int)x + 8, (int)y + 10, title, 2, dim ? 0xb9c9d0 : 0xf1f5f6,
                    width - 16);
    gfx_text_within(screen, (int)x + 8, (int)y + 35, detail, 1, 0xb9c9d0, width - 16);
}

/* The open pages as cards, a row of columns at a time from page_offset's
 * row: a title (or the address) over the address; a parked page is dim
 * until it starts again. */
static void page_list_render(struct framebuffer *screen, unsigned x, unsigned y) {
    (void)x;
    (void)y;
    if (!panel || desktop_wifi_visible() || !list_rows()) return;
    unsigned columns = page_host_card_columns(), width = page_host_card_width();
    gfx_rect(screen, 0, LIST_TOP, (int)screen_width, (int)(list_bottom() - LIST_TOP), 0x17232c);
    if (!page_count())
        gfx_text(screen, DESKTOP_MARGIN, LIST_TOP + 4, "PAGES YOU OPEN SHOW HERE", 1, 0xb9c9d0);
    unsigned index = 0, shown = 0, first = page_offset * columns, room = list_rows() * columns;
    for (struct page *p = pages; p && shown < room; p = p->next) {
        if (p->app || index++ < first) continue;
        const char *label = p->browser.title[0] ? p->browser.title : p->browser.url;
        page_host_card(screen, page_host_card_x(shown % columns),
                       LIST_TOP + shown / columns * CARD_PITCH, width,
                       label[0] ? label : "LOADING PAGE...", p->browser.url, p->parked);
        ++shown;
    }
}

/* app is running: a page of its own is open. */
static bool running(const struct app *app) {
    for (struct page *p = pages; app && p; p = p->next)
        if (p->app == app) return true;
    return false;
}

/* The system programs' buttons, then the dock: its band and each app's icon
 * and name; a green bar under a running one. */
static void launcher_render(struct framebuffer *screen) {
    unsigned apps = apps_count(), top = launcher_top(), columns = dock_columns(), band = band_top();
    gfx_rect(screen, 0, (int)band, (int)screen_width, (int)(SCREEN_HEIGHT - band), 0x1c2c35);
    page_host_button(screen, FILER_X, system_top(), BUTTON_WIDTH, "FILER", running(apps_filer()));
    page_host_button(screen, UPDATER_X, system_top(), BUTTON_WIDTH, "UPDATER",
                     running(apps_updater()));
    for (unsigned i = 0; i < apps; ++i) {
        const struct app *app = app_at(i);
        int x = (int)(DESKTOP_MARGIN + i % columns * APP_PITCH),
            y = (int)(top + i / columns * APP_PITCH);
        gfx_rect(screen, x, y, APP_BUTTON, APP_BUTTON, 0x31515c);
        gfx_image(screen, x + (APP_BUTTON - APP_ICON_SIZE) / 2, y + 5, APP_ICON_SIZE, APP_ICON_SIZE,
                  app->icon);
        gfx_text(screen, x + (APP_BUTTON - gfx_text_width(app->name, 1)) / 2, y + 56, app->name, 1,
                 0xf1f5f6);
        if (running(app)) gfx_rect(screen, x + 24, y + 67, APP_BUTTON - 48, 3, 0x61e0bd);
    }
}

static void header_button(struct framebuffer *screen, unsigned x, const char *text) {
    page_host_button(screen, x, HEADER_Y, BUTTON_WIDTH, text, false);
}

/* The header's right end: the clock (or the volume while it changes), then,
 * a gap on as the buttons are spaced, the battery, whose outline is 44x22
 * so that "100" fits inside at the clock's size, level with the clock's
 * digits. */
enum { STATUS_WIDTH = 128, CLOCK_X = 2, BATTERY_X = 66, BATTERY_Y = 12, BATTERY_W = 44,
       BATTERY_H = 22 };

static unsigned status_left(void) { return screen_width - STATUS_WIDTH; }

/* A page's title in its top bar, between the buttons and the clock: the
 * page's title, else its address, or the app's name. */
static unsigned title_left(void) { return BACK_X + BUTTON_WIDTH + DESKTOP_SPACE; }

static unsigned title_right(void) { return status_left() - 8; }

static void title_render(struct framebuffer *screen, unsigned x, unsigned y) {
    (void)x;
    (void)y;
    unsigned left = title_left(), right = title_right();
    struct page *p = page(selected);
    if (panel || right <= left || !p) return;
    gfx_rect(screen, (int)left, 0, (int)(right - left), WEB_TOP, 0x17232c);
    const char *text = p->app ? p->app->name : p->browser.title[0] ? p->browser.title
                                                                   : p->browser.url;
    gfx_text_within(screen, (int)left, 17, text, 2, 0xb9c9d0, right - left);
}

/* The desktop's status lines, in the title's place in small type: the
 * storage and the remote desktop's viewer, if it has one; then, in green,
 * what is wrong (randomness, devices) and last the answer to the latest
 * action. Three fit: of more, the last three show. */
static void desktop_status_render(struct framebuffer *screen) {
    enum { SHOWN = 3, PITCH = 12 };
    char remote[REMOTE_STATUS_MAX];
    const char *lines[5 + DEVICES];
    unsigned count = 0, left = title_left(), right = title_right();
    if (right <= left) return;
    lines[count++] = storage_session ? "TEMPORARY SESSION / DATA CLEARS ON REBOOT"
                     : storage_ready ? "PERSISTENT STORAGE READY"
                                     : "PERSISTENT STORAGE UNAVAILABLE";
    if (remote_desktop_status(remote)) lines[count++] = remote;
    unsigned notes = count;
    if (!entropy_ready) {
        lines[count++] = "SECURE RANDOMNESS UNAVAILABLE";
        if (entropy_message[0]) lines[count++] = entropy_message;
    }
    for (unsigned i = 0; i < DEVICES; ++i)
        if (device_message[i][0]) lines[count++] = device_message[i];
    if (browser_message) lines[count++] = browser_message;
    unsigned first = count > SHOWN ? count - SHOWN : 0;
    int y = (int)(WEB_TOP - 7 - (count - first - 1) * PITCH) / 2;
    for (unsigned i = first; i < count; ++i, y += PITCH)
        gfx_text_within(screen, (int)left, y, lines[i], 1, i < notes ? 0xb9c9d0 : 0x61e0bd,
                        right - left);
}

static void page_header_render(struct framebuffer *screen, unsigned x, unsigned y) {
    (void)x;
    (void)y;
    gfx_rect(screen, 0, 0, (int)status_left(), WEB_TOP, 0x17232c);
    if (panel) {
        /* A label centred in the first place, not a button. */
        gfx_text(screen, SOS2_X + (BUTTON_WIDTH - gfx_text_width("SOS2", 2)) / 2,
                 HEADER_Y + (CONTROL_HEIGHT - 16) / 2, "SOS2", 2, 0xf1f5f6);
        if (!desktop_wifi_visible()) {
            header_button(screen, WIFI_X, "WI-FI");
            header_button(screen, REMOTE_X,
                          remote_desktop_on() ? remote_desktop_password() : "REMOTE");
            desktop_status_render(screen);
            return;
        }
    } else header_button(screen, CLOSE_X, "CLOSE");
    header_button(screen, HOME_X, "HOME");
    header_button(screen, BACK_X, "BACK");
    title_render(screen, 0, 0);
}

/* A bar, filled to the level: white for the speakers, green for
 * headphones. */
static void volume_render(struct framebuffer *screen) {
    unsigned color = volume_headphones ? 0x61e0bd : 0xf1f5f6;
    int x = (int)(status_left() + CLOCK_X);
    gfx_rect(screen, x, 18, 58, 14, color);
    gfx_rect(screen, x + 2, 20, 54, 10, 0x17232c);
    if (volume_level) gfx_rect(screen, x + 3, 21, 52 * volume_level / volume_steps, 8, color);
}

/* The outline is green on a charger and red at 15 % or less. While the
 * battery charges, a plus on its level bar; otherwise the percentage, in
 * white at the clock's size over the level bar in a darker shade of the
 * outline, so the digits read on the bar and beside it alike. Without a
 * gauge, an empty outline. */
static void battery_render(struct framebuffer *screen) {
    const struct battery_view *b = &status_battery;
    bool low = b->percent <= 15;
    unsigned color = !b->available ? 0xb9c9d0 : b->charger ? 0x61e0bd : low ? 0xef7766 : 0xf1f5f6;
    const int left = (int)(status_left() + BATTERY_X);
    gfx_rect(screen, left, BATTERY_Y, BATTERY_W, BATTERY_H, color);
    gfx_rect(screen, left + 2, BATTERY_Y + 2, BATTERY_W - 4, BATTERY_H - 4, 0x17232c);
    gfx_rect(screen, left + BATTERY_W, BATTERY_Y + 7, 3, BATTERY_H - 14, color);
    if (!b->available) return;
    int bar = (int)((BATTERY_W - 6) * b->percent / 100);
    if (b->charging) {
        gfx_rect(screen, left + 3, BATTERY_Y + 3, bar, BATTERY_H - 6, color);
        int x = left + BATTERY_W / 2, y = BATTERY_Y + BATTERY_H / 2;
        gfx_rect(screen, x - 2, y - 6, 4, 12, 0x17232c);
        gfx_rect(screen, x - 6, y - 2, 12, 4, 0x17232c);
        gfx_rect(screen, x - 1, y - 5, 2, 10, color);
        gfx_rect(screen, x - 5, y - 1, 10, 2, color);
        return;
    }
    gfx_rect(screen, left + 3, BATTERY_Y + 3, bar, BATTERY_H - 6,
             b->charger ? 0x1f5c4e
             : low      ? 0x73302a
                        : 0x31515c);
    char digits[12];
    *decimal(digits, b->percent) = 0;
    gfx_text(screen, left + (BATTERY_W - gfx_text_width(digits, 2)) / 2, BATTERY_Y + 4, digits, 2,
             0xf1f5f6);
}

static void status_render(struct framebuffer *screen, unsigned x, unsigned y) {
    (void)x;
    (void)y;
    gfx_rect(screen, (int)status_left(), 0, STATUS_WIDTH, WEB_TOP, 0x17232c);
    if (volume_until) volume_render(screen);
    char time[6] = "--:--";
    if (status_minute != UINT64_MAX) {
        unsigned hour = (unsigned)(status_minute / 60 % 24),
                 minute = (unsigned)(status_minute % 60);
        time[0] = '0' + hour / 10;
        time[1] = '0' + hour % 10;
        time[3] = '0' + minute / 10;
        time[4] = '0' + minute % 10;
    }
    if (!volume_until) gfx_text(screen, (int)(status_left() + CLOCK_X), 16, time, 2, 0xf1f5f6);
    battery_render(screen);
}

static void status_tick(void) {
    uint64_t now = loop_time_us();
    if (volume_until && now >= volume_until) {
        volume_until = 0;
        page_host_redraw_region(status_left(), 0, STATUS_WIDTH, WEB_TOP, status_render);
    }
    if (now < status_next) return;
    status_next = now + STATUS_PERIOD_US;
    uint64_t us = 0, minute = system_clock_read(&us) ? us / 60000000 : UINT64_MAX;
    struct battery_view battery = *battery_view();
    if (battery.percent > 100) battery.available = false;
    if (minute != status_minute || battery.available != status_battery.available ||
        battery.percent != status_battery.percent || battery.charger != status_battery.charger ||
        battery.charging != status_battery.charging) {
        status_minute = minute;
        status_battery = battery;
        page_host_redraw_region(status_left(), 0, STATUS_WIDTH, WEB_TOP, status_render);
    }
}

void page_host_volume(unsigned level, unsigned steps, bool headphones) {
    volume_level = level;
    volume_steps = steps ? steps : 1;
    volume_headphones = headphones;
    volume_until = time_us() + VOLUME_SHOWN_US;
    page_host_redraw_region(status_left(), 0, STATUS_WIDTH, WEB_TOP, status_render);
}

static void browser_render(struct framebuffer *screen) {
    if (!panel) return;
    if (desktop_wifi_visible()) {
        desktop_wifi_render(screen);
        return;
    }
    gfx_rect(screen, 0, WEB_TOP, (int)screen_width, WEB_HEIGHT, 0x17232c);
    address_render(screen);
    page_host_button(screen, open_x(), ADDRESS_Y, BUTTON_WIDTH, "OPEN", false);
    page_list_render(screen, 0, 0);
    launcher_render(screen);
}

/* The current pass's next band, and once it is the last, the region shown. */
static void web_pass_step(void) {
    if (web_pass.next >= web_pass.bottom) return;
    unsigned rows = WEB_BAND_PIXELS / web_pass.width;
    if (!rows) rows = 1;
    unsigned end = web_pass.bottom - web_pass.next > rows ? web_pass.next + rows : web_pass.bottom;
    (void)display_draw_region(display, &composition, web_pass.left, web_pass.next + WEB_TOP,
                              web_pass.width, end - web_pass.next);
    web_pass.next = end;
    if (end == web_pass.bottom) {
        bool page = hints_deliver(&pass_hints);
        display_show_region(display, &composition, web_pass.left, web_pass.top + WEB_TOP,
                            web_pass.width, web_pass.bottom - web_pass.top);
        if (page) probe_handoff(pass_presented_us);
    }
}

bool page_host_frame_pending(void) { return web_damage.right || web_pass.next < web_pass.bottom; }

void page_host_render(void) {
    if (boot_url_retry_at && loop_time_us() >= boot_url_retry_at) {
        boot_url_retry_at = 0;
        boot_url_due = true;
    }
    if (boot_url_due) {
        boot_url_due = false;
        boot_url_opened = true;
        int32_t slot = open_url(boot_url);
        if (slot >= 0) boot_slot = (unsigned)slot;
        else boot_url_retry_at = loop_time_us() + 1000000;
    }
    park_for_memory();
    /* A page no longer shown: its hints go now, its pixels never coming. */
    if (panel || hints.slot != selected) hints_flush();
    status_tick();
    screen_keyboard_tick(&keyboard, loop_time_us(), soft_emit, 0);
    if (!display || (!dirty && !address_damage && !keyboard_damage && !widget_count &&
                     !page_host_frame_pending()))
        return;
    /* A phone scanout is uncached. Comparing a whole frame to highlight one
     * key can exceed the touch report deadline and turn its release into a
     * cancellation. Paint key/entry damage directly, and postpone unrelated
     * full redraws until the control gesture ends, including settings buttons
     * and fields. Web drags still paint. No touch deadline is relaxed. */
    bool holding_control =
        pressed && (panel || toolbar_press >= 0 || (keyboard.visible && keyboard.pressed >= 0));
    /* Drivers may cache the selected page's view. A page drawing CPU frames is
     * cached only unobscured and at full height: keyboard and settings
     * overlays continue through the general compositor path. GPU frames never
     * enter the composition, so the display always draws them from the page's
     * snapshot, above the keyboard if it is up. Slots never expose GPU IDs. */
    struct page *visible_page = panel ? 0 : page(selected);
    bool gpu_view = visible_page && visible_page->ready && visible_page->gpu_frames;
    uint32_t view = gpu_view || (visible_page && visible_page->ready && !keyboard.visible &&
                                 visible_page->viewport == WEB_HEIGHT)
                        ? selected
                        : UINT32_MAX;
    unsigned view_height = gpu_view ? visible_page->viewport : WEB_HEIGHT;
    if (!dirty || (frame_presented && holding_control)) {
        /* No full redraw: the composition still shows composed_view. A GPU
         * driver given the new view now would cache those stale pixels (e.g. a
         * just-hidden keyboard) as the page, so use the general path until the
         * postponed redraw composes it. A page update covering the whole
         * viewport (e.g. the first frame after Open) recomposes the page area
         * below, so the driver may cache that view again. */
        if (view != UINT32_MAX && !gpu_view && web_damage.right >= screen_width && !web_damage.left &&
            !web_damage.top && web_damage.bottom >= visible_page->viewport)
            composed_view = view;
        display_page_view(gpu_view || view == composed_view ? view : UINT32_MAX, view_height);
        /* Damage that comes during a pass waits for the next. */
        if (web_damage.right && web_pass.next >= web_pass.bottom) {
            unsigned height = visible_page ? visible_page->viewport : 0;
            unsigned bottom = web_damage.bottom < height ? web_damage.bottom : height;
            if (visible_page && visible_page->ready && web_damage.top < bottom) {
                unsigned x = web_damage.left, y = web_damage.top + WEB_TOP,
                         width = web_damage.right - x, rows = bottom - web_damage.top;
                /* The display already holds GPU frames: show them, copy nothing. */
                if (visible_page->gpu_frames) display_damage(x, y, width, rows);
                else {
                    for (unsigned row = web_damage.top; row < bottom; ++row)
                        memcpy(composition_pixels + (row + WEB_TOP) * screen_width + x,
                               visible_page->pixels + row * screen_width + x, width * 4);
                    web_pass =
                        (__typeof__(web_pass)){x, width, web_damage.top, web_damage.top, bottom};
                    /* A remote viewer moves a scroll's pixels too, if all of
                     * them show (none under the keyboard). */
                    if (hints.queued && hints.scrolled && !hints.whole &&
                        hints.scroll.rect.y + hints.scroll.rect.height <= height)
                        remote_desktop_scroll(&hints.scroll, WEB_TOP);
                    pass_hints = hints;
                    hints_clear(&hints);
                    pass_presented_us = presented_us;
                }
            }
            web_damage.right = web_damage.bottom = 0;
            /* Damage the composition did not take: no driver keeps that view. */
            hints_deliver(&hints);
        }
        web_pass_step();
        for (unsigned i = 0; i < widget_count; ++i) {
            const struct widget_damage *d = &widget_damage[i];
            d->paint(&composition, d->x, d->y);
            (void)display_present_region(display, &composition, d->x, d->y, d->width, d->height);
        }
        widget_count = 0;
        if (address_damage && panel && !desktop_wifi_visible()) {
            address_render(&composition);
            (void)display_present_region(display, &composition, DESKTOP_MARGIN, ADDRESS_Y,
                                         address_width(), CONTROL_HEIGHT);
        }
        if (keyboard.visible) {
            struct screen_key key;
            for (unsigned id = 0; id < 64 && screen_keyboard_key(&keyboard, id, &key); ++id) {
                if (!(keyboard_damage & (UINT64_C(1) << id))) continue;
                struct framebuffer tile = composition;
                tile.pixels = (unsigned char *)composition.pixels +
                              (size_t)key.y * composition.stride + (size_t)key.x * 4;
                tile.width = key.w;
                tile.height = key.h;
                screen_keyboard_render(&keyboard, &tile, key.x, key.y);
                (void)display_present_region(display, &composition, key.x, key.y, key.w, key.h);
            }
        }
        address_damage = false;
        keyboard_damage = 0;
        return;
    }
    /* This full redraw composes the view before the driver's next poll. The
     * composition holds the page's pixels only for CPU frames. */
    display_page_view(view, view_height);
    composed_view = gpu_view ? UINT32_MAX : view;
    struct framebuffer *physical = display;
    struct framebuffer *display = &composition;
    gfx_rect(display, 0, 0, (int)screen_width, SCREEN_HEIGHT, 0x17232c);
    page_header_render(display, 0, 0);
    if (!panel) {
        struct page *p = page(selected);
        if (p && p->ready && p->gpu_frames) {
            /* The display draws GPU frames from the page's snapshot. */
        } else if (p && p->ready) {
            struct framebuffer page_frame = {.pixels = p->pixels,
                                             .width = screen_width,
                                             .height = p->viewport,
                                             .stride = screen_width * 4,
                                             .format = PIXEL_XRGB8888};
            struct framebuffer target = *display;
            target.pixels = (unsigned char *)display->pixels + WEB_TOP * display->stride;
            target.width = screen_width;
            target.height = p->viewport;
            (void)gfx_present(&target, &page_frame);
        } else {
            gfx_rect(display, 0, WEB_TOP, (int)screen_width, WEB_HEIGHT, 0xf5f1e8);
            gfx_text(display, 40, 140, "LOADING PAGE...", 2, 0x17232c);
        }
    }
    status_render(display, status_left(), 0);
    browser_render(display);
    screen_keyboard_render(&keyboard, display, 0, 0);
    /* The pass this replaces, and the page's pixels composed whole. */
    hints_deliver(&pass_hints);
    bool page = hints_deliver(&hints);
    (void)display_present(physical, display);
    if (page) probe_handoff(presented_us);
    frame_presented = true;
    address_damage = false;
    keyboard_damage = 0;
    widget_count = 0;
    dirty = false;
    web_damage.right = web_damage.bottom = 0;
    web_pass.next = web_pass.bottom = 0;
}
