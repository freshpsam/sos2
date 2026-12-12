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
    bool ready, keyboard_wanted, multitouch;
    /* What the process's last surface event told it (USER_EVENT_SURFACE):
     * the rows in view; surface_told is false until its first. Read when the
     * process reads its events (surface_changed), so no change of the
     * desktop's has to tell. */
    bool surface_told;
    unsigned surface_rows;
    bool command_told; /* The command that waits had its USER_EVENT_COMMAND */
    /* SYS_HAPTIC_TAP: presses sent here that may each still get a buzz, until
     * tap_until, 250 ms after the latest. */
    unsigned taps;
    uint64_t tap_until;
    /* The app this slot runs (include/apps.h), or NULL for a web page. Apps
     * start from the dock and stay out of the open pages' cards. */
    const struct app *app;
    /* parked: its process gave its memory back (park_for_memory), and
     * opening it starts it again at browser.url. shown: when it was last on
     * screen. */
    bool parked;
    uint64_t shown;
    struct user_event events[EVENT_COUNT];
    struct user_browser_state browser;
    struct user_browser_command command;
    uint32_t pixels[]; /* screen_width by USER_SURFACE_HEIGHT */
};

/* The screen's width, which pages' surfaces share: its shape at
 * SCREEN_HEIGHT rows (display_screen_width). Cached: row loops read it. */
static unsigned screen_width __attribute__((section(".cpu_private")));

static unsigned page_pages(void) {
    return (unsigned)((sizeof(struct page) + (size_t)screen_width * USER_SURFACE_HEIGHT * 4 +
                       PAGE_SIZE - 1) /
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

static unsigned page_offset, dock_offset;

/* The desktop under its top bar, in groups DESKTOP_SPACE apart (the bar
 * keeps half of the first under its buttons): the address row, the open
 * pages as cards in as many columns as the width takes, and along the
 * bottom the dock: the system programs' buttons over the apps'. */
enum {
    ADDRESS_Y = SURFACE_TOP + DESKTOP_GAP,
    LIST_TOP = ADDRESS_Y + CONTROL_HEIGHT + DESKTOP_SPACE,
    CARD_HEIGHT = PAGE_CARD_HEIGHT,
    CARD_PITCH = PAGE_CARD_PITCH,
    ACTION_APP = 500,
    ACTION_PAGE = 1000,
    APP_BUTTON = 72,
    DOCK_ARROW = APP_BUTTON / 2,
    DOCK_SLOTS = 10,
    TAP_WINDOW_US = 250000,
    TAP_CREDITS = 4,
    VOLUME_SHOWN_US = 2000000,
    NOTICE_SHOWN_US = 5000000
};

static unsigned list_bottom(void), list_rows(void), title_left(void), title_right(void),
    status_left(void);
static void title_render(struct framebuffer *, unsigned, unsigned);
static void title_damage(void);
static int list_drag_y;
static unsigned list_drag_offset;
static bool list_dragging;
static void scroll_pages(int offset);
static void page_list_render(struct framebuffer *, unsigned, unsigned);

static struct framebuffer *display;
static bool dirty, pressed;

/* The cards (page_host.h): the screen is at least USER_SURFACE_WIDTH_MIN wide, two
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

/* What the page the composition shows has presented since the composition
 * last took its pixels; pass_presents is what the pass now drawing took.
 * scrolled without mixed is one scroll with nothing presented before it,
 * which a remote viewer can repeat on its own copy. */
struct presents {
    bool any, scrolled, mixed;
    unsigned slot;
    struct user_surface_scroll scroll;
};
/* Cached, as CPU 0 alone reads them, every turn; zero is empty. */
static struct presents presents __attribute__((section(".cpu_private"))),
    pass_presents __attribute__((section(".cpu_private")));

/* Empties it: true when there was anything. */
static bool presents_take(struct presents *p) {
    bool any = p->any;
    p->any = p->scrolled = p->mixed = false;
    return any;
}

/* The shown page presented: a scroll, or changed pixels. */
static void presented(unsigned slot, const struct user_surface_scroll *s) {
    if (presents.slot != slot) presents_take(&presents);
    if (s && presents.any) presents.mixed = true;
    else if (s) {
        presents.scroll = *s;
        presents.scrolled = true;
    }
    presents.any = true;
    presents.slot = slot;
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

/* A page's pixels go: so does what it presented. */
static void view_closed(unsigned slot) {
    if (presents.slot == slot) presents_take(&presents);
    if (pass_presents.slot == slot) presents_take(&pass_presents);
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
/* The physical screen stays on its chosen input path until every contact
 * lifts. The owner can disappear sooner, for example when Home is pressed. */
static struct touchscreen {
    int owner;
    bool raw, primary_down;
    uint16_t present, captured;
    struct touch_point points[USER_TOUCH_CONTACT_MAX], starts[USER_TOUCH_CONTACT_MAX];
} touch = {.owner = -1};
static struct screen_keyboard keyboard;
/* CPU-only retained composition, screen_width by SCREEN_HEIGHT. Device queues
 * take their own snapshots; no DMA engine sees this cached surface or the
 * CPU-private section directly. */
static uint32_t composition_pixels[USER_SURFACE_WIDTH_MAX * SCREEN_HEIGHT]
    __attribute__((aligned(4096), section(".cpu_private")));
static struct framebuffer composition;
static bool panel, address_edit, address_all;
static char address[USER_BROWSER_URL_MAX + 1];
/* sos2.open's URL, which the render opens after the first address and
 * again whenever its page closes (its process ended: a crash); an open or a
 * start that fails (no memory yet) is tried again a second later. */
static char boot_url[USER_BROWSER_URL_MAX + 1];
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
static bool navigate_address(const char *text, char out[USER_BROWSER_URL_MAX + 1]);
static int32_t open_url(const char *url);
static void address_key(const struct user_event *, char text);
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

/* SYS_BROWSER_NOTICE: a page's line in the top bar, in the title's place,
 * until notice_until (0: none); a tap on it shows notice_slot's page. */
static char notice[USER_BROWSER_TITLE_MAX + 1];
static unsigned notice_slot;
static uint64_t notice_until;

enum {
    ACTION_ADDRESS = 100,
    ACTION_OPEN,
    ACTION_CLOSE,
    ACTION_WIFI,
    ACTION_UPDATE,
    ACTION_SHELL,
    ACTION_DOCK_BACK,
    ACTION_DOCK_NEXT,
    ACTION_HOME,
    ACTION_NOTICE
};

/* The top bar's two places, a button's size and spacing from the left
 * margin: CLOSE and HOME over a page or an app; SOS2 and HOME on the Wi-Fi
 * screen; SOS2 and WI-FI on the desktop. HOME shows on every device, whether
 * or not it has a Home key too (the Redmi 2's below its display, a
 * keyboard's). A page's title follows the places, on the desktop its status
 * lines. The clock and the battery are at the right end (STATUS_WIDTH).
 * Everything below the top bar is the page's or the app's own: a web page's
 * side bar, with its Back and Refresh, is the browser program's. */
enum {
    HEADER_Y = (SURFACE_TOP - CONTROL_HEIGHT) / 2,
    CLOSE_X = DESKTOP_MARGIN,
    HOME_X = CLOSE_X + BUTTON_PITCH,
    SOS2_X = CLOSE_X,
    WIFI_X = HOME_X,
    SHELL_X = DESKTOP_MARGIN,
    UPDATE_X = SHELL_X + BUTTON_PITCH
};

static bool in_button(unsigned x, unsigned left) { return x >= left && x < left + BUTTON_WIDTH; }

/* The top bar's button at a point. */
static int header_hit(unsigned x, unsigned y) {
    if (notice_until && y < SURFACE_TOP && x >= title_left() && x < title_right())
        return ACTION_NOTICE;
    if (y < HEADER_Y || y >= HEADER_Y + CONTROL_HEIGHT) return -1;
    if (panel && !desktop_wifi_visible())
        return in_button(x, WIFI_X) ? ACTION_WIFI : -1;
    if (!panel && in_button(x, CLOSE_X)) return ACTION_CLOSE;
    return in_button(x, HOME_X) ? ACTION_HOME : -1;
}

/* The address field spans the width but for Open. It never moves. */
static unsigned address_width(void) { return screen_width - 2 * DESKTOP_MARGIN - BUTTON_PITCH; }

static unsigned address_chars(void) { return (address_width() - 2 * DESKTOP_INSET) / 12; }

static unsigned open_x(void) { return DESKTOP_MARGIN + address_width() + DESKTOP_GAP; }

/* Paging always advances ten projects. Fit the arrows by tightening the
 * gaps first, then the tiles on narrow screens. Keep the last page aligned
 * with the full pages so the same tap always hits the same slot. */
struct dock_row {
    unsigned first, left, width, pitch;
    bool back, next;
};

static unsigned dock_first(void) {
    unsigned count = apps_count();
    if (dock_offset >= count) dock_offset = count ? (count - 1) / DOCK_SLOTS * DOCK_SLOTS : 0;
    return dock_offset;
}

static struct dock_row dock_row(void) {
    unsigned first = dock_first(), count = apps_count();
    bool paged = count > DOCK_SLOTS;
    unsigned slots = paged || !count ? DOCK_SLOTS : count;
    unsigned span = screen_width - 2 * DESKTOP_MARGIN - (paged ? 2 * DOCK_ARROW : 0);
    unsigned gaps = slots - 1 + (paged ? 2 : 0);
    unsigned gap = span >= slots * APP_BUTTON + gaps * DESKTOP_GAP ? DESKTOP_GAP : 2;
    unsigned width = (span - gaps * gap) / slots;
    if (width > APP_BUTTON) width = APP_BUTTON;
    unsigned pitch = width + gap;
    unsigned left = paged ? (screen_width - slots * pitch + gap) / 2 : DESKTOP_MARGIN;
    return (struct dock_row){.first = first, .left = left, .width = width, .pitch = pitch,
                             .back = first > 0, .next = first + DOCK_SLOTS < count};
}

static unsigned next_arrow_x(void) { return screen_width - DESKTOP_MARGIN - DOCK_ARROW; }

static unsigned launcher_top(void) {
    return apps_count() ? SCREEN_HEIGHT - DESKTOP_SPACE - APP_BUTTON : SCREEN_HEIGHT;
}

static unsigned band_top(void) {
    return apps_count() ? launcher_top() - DESKTOP_SPACE : SCREEN_HEIGHT;
}

static unsigned system_top(void) { return band_top() - DESKTOP_SPACE - CONTROL_HEIGHT; }

/* The cards end a group's space above the system programs' buttons. */
static unsigned list_bottom(void) { return system_top() - DESKTOP_SPACE; }

static unsigned list_rows(void) {
    unsigned bottom = list_bottom();
    return bottom + DESKTOP_GAP > LIST_TOP ? (bottom + DESKTOP_GAP - LIST_TOP) / CARD_PITCH : 0;
}

static int launcher_hit(unsigned x, unsigned y) {
    unsigned top = launcher_top();
    if (y < top || y >= top + APP_BUTTON) return -1;
    struct dock_row row = dock_row();
    if (row.back && x >= DESKTOP_MARGIN && x < DESKTOP_MARGIN + DOCK_ARROW)
        return ACTION_DOCK_BACK;
    if (row.next && x >= next_arrow_x() && x < next_arrow_x() + DOCK_ARROW)
        return ACTION_DOCK_NEXT;
    if (x < row.left) return -1;
    x -= row.left;
    unsigned index = x / row.pitch;
    if (index >= DOCK_SLOTS || x % row.pitch >= row.width) return -1;
    const struct app *app = app_at(row.first + index);
    return app && app->runnable ? ACTION_APP + (int)index : -1;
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

static struct user_event focus_event(unsigned slot, unsigned type) {
    return (struct user_event){.type = type,
                               .flags = focused == (int)slot ? USER_EVENT_FOCUSED : 0,
                               .modifiers = focused == (int)slot ? current_modifiers : 0};
}

static void forget_touches(int slot) {
    if (touch.owner != slot) return;
    touch.owner = -1;
    touch.captured = 0;
}

static bool touch_motion(const struct user_event *event) {
    return event->type == USER_EVENT_TOUCH && event->flags == USER_EVENT_DOWN;
}

static unsigned touch_distance(const struct user_event *event) {
    struct touch_point start = touch.starts[event->code];
    int dx = event->x - (int)start.x, dy = event->y - (int)start.y;
    return (dx < 0 ? -dx : dx) + (dy < 0 ? -dy : dy);
}

static bool merge_touch_motion(struct page *p, const struct user_event *event) {
    if (!touch_motion(event)) return false;
    /* Keep the latest and farthest reports for each contact in the trailing
     * run of moves, so a swipe back to its start cannot become a tap. */
    unsigned latest = 0, latest_distance = 0, replace = 0;
    unsigned distance = touch_distance(event);
    for (unsigned back = 1; back <= p->count && back <= 2 * USER_TOUCH_CONTACT_MAX; ++back) {
        unsigned at = (p->head + p->count - back) % EVENT_COUNT;
        const struct user_event *prior = &p->events[at];
        if (!touch_motion(prior) || prior->modifiers != event->modifiers) break;
        if (prior->code != event->code) continue;
        unsigned prior_distance = touch_distance(prior);
        if (latest) {
            replace = prior_distance < latest_distance ? back : latest;
            break;
        }
        if (prior_distance <= distance) {
            replace = back;
            break;
        }
        latest = back;
        latest_distance = prior_distance;
    }
    if (!replace) return false;
    unsigned at = (p->head + p->count - replace) % EVENT_COUNT;
    for (unsigned i = 1; i < replace; ++i)
        p->events[(at + i - 1) % EVENT_COUNT] = p->events[(at + i) % EVENT_COUNT];
    p->events[(p->head + p->count - 1) % EVENT_COUNT] = *event;
    return true;
}

static void reset_page_input(struct page *p) {
    unsigned slot = p->slot;
    p->head = 0;
    p->count = 1;
    forget_keys(slot);
    if (pointer_owner == (int)slot) pointer_owner = -1;
    forget_touches((int)slot);
    p->events[0] = focus_event(slot, USER_EVENT_RESET);
}

static void enqueue(unsigned slot, struct user_event event) {
    struct page *p = page(slot);
    if (!p || merge_touch_motion(p, &event)) return;
    if (p->count == EVENT_COUNT) {
        /* Lost releases cannot leave a drag, modifier or key held. Drop stale
         * input and explicitly reset WebKit instead of synthesizing a click. */
        reset_page_input(p);
        if (focused == (int)slot) {
            screen_keyboard_cancel(&keyboard, 0, 0);
            dirty = true;
        }
        return;
    }
    /* Pure motion can replace pure motion, never a button/key transition. */
    if (p->count && event.type == USER_EVENT_POINTER && !event.code &&
        !(event.flags & USER_EVENT_CANCEL)) {
        unsigned at = (p->head + p->count - 1) % EVENT_COUNT;
        if (p->events[at].type == USER_EVENT_POINTER && !p->events[at].code &&
            p->events[at].flags == event.flags && p->events[at].modifiers == event.modifiers) {
            p->events[at] = event;
            return;
        }
    }
    p->events[(p->head + p->count++) % EVENT_COUNT] = event;
}

static void enqueue_touch(unsigned slot, unsigned id, unsigned flags) {
    struct touch_point point = touch.points[id];
    enqueue(slot, (struct user_event){.type = USER_EVENT_TOUCH, .code = id, .flags = flags,
                                      .modifiers = current_modifiers, .x = point.x, .y = point.y});
}

static void end_touch(unsigned slot, unsigned id, unsigned flags) {
    touch.captured &= ~(1u << id);
    enqueue_touch(slot, id, flags);
}

static void cancel_touches(void) {
    if (touch.owner < 0) return;
    unsigned slot = (unsigned)touch.owner;
    for (unsigned id = 0; id < USER_TOUCH_CONTACT_MAX; ++id)
        if (touch.captured & (1u << id)) end_touch(slot, id, USER_EVENT_CANCEL);
    forget_touches((int)slot);
}

static void credit_tap(struct page *p) {
    uint64_t now = time_us();
    if (now >= p->tap_until) p->taps = 0;
    if (p->taps < TAP_CREDITS) ++p->taps;
    p->tap_until = now + TAP_WINDOW_US;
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
        forget_touches(old);
        page(old)->count = page(old)->head = 0;
        forget_keys(old);
        enqueue(old, focus_event(old, USER_EVENT_FOCUS));
    }
    if (next >= 0) {
        page(next)->count = page(next)->head = 0;
        forget_keys(next);
        enqueue(next, focus_event(next, USER_EVENT_FOCUS));
    }
    update_keyboard();
}

static void soft_emit(void *context, const struct user_event *key, char text) {
    (void)context;
    if (key->flags & USER_EVENT_DOWN) {
        if (!(key->flags & USER_EVENT_REPEAT))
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
    struct user_event event = *key;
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
                              ? screen_keyboard_top(&keyboard) - SURFACE_TOP
                              : USER_SURFACE_HEIGHT;
        if (touch.owner == (int)slot && height < p->viewport)
            for (unsigned id = 0; id < USER_TOUCH_CONTACT_MAX; ++id)
                if ((touch.captured & (1u << id)) && touch.points[id].y >= height)
                    end_touch(slot, id, USER_EVENT_CANCEL);
        p->viewport = height;
    }
}

int32_t page_host_surface_keyboard(unsigned slot, unsigned enabled) {
    struct page *p = page(slot);
    if (enabled > 1) return USER_EINVAL;
    if (!display || !p) return USER_ENODEV;
    p->keyboard_wanted = enabled != 0;
    update_keyboard();
    return 0;
}

int32_t page_host_surface_multitouch(unsigned slot, unsigned enabled) {
    struct page *p = page(slot);
    if (enabled > 1) return USER_EINVAL;
    if (!display || !p) return USER_ENODEV;
    if (!p->app) return USER_ENOSYS;
    p->multitouch = enabled != 0;
    if (!enabled && touch.owner == (int)slot) cancel_touches();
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
    enqueue(slot, (struct user_event){.type = USER_EVENT_POINTER,
                                      .flags = USER_EVENT_CANCEL,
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
    touch = (struct touchscreen){.owner = -1};
    address_edit = address_all = false;
    panel_press = -1;
    browser_message = 0;
    status_minute = UINT64_MAX;
    status_battery = (struct battery_view){0};
    status_next = 0;
    desktop_wifi_close();
    desktop_wifi_network_status(0);
}

/* The command that has the page's process open url. */
static void navigate(struct page *p, const char *url) {
    p->command = (struct user_browser_command){.action = USER_BROWSER_NAVIGATE};
    p->command_told = false;
    strcpy(p->command.url, url);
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
    navigate(p, p->browser.url);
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

static bool in_surface(const struct page *p, const struct pointer_event *point) {
    return point->x < screen_width && point->y >= SURFACE_TOP && point->y < SURFACE_TOP + p->viewport;
}

static struct page *multitouch_page(void) {
    if (!display || !screen_active || panel || focused < 0 || (unsigned)focused != selected) return 0;
    struct page *p = page(selected);
    return p && p->multitouch ? p : 0;
}

bool page_host_touch_wanted(void) { return touch.raw || multitouch_page(); }

static void route_contacts(struct page *p, const struct touch_frame *frame, uint16_t previous) {
    for (unsigned id = 0; id < USER_TOUCH_CONTACT_MAX; ++id) {
        unsigned bit = 1u << id;
        if ((touch.captured & bit) && !(frame->active & bit))
            end_touch(p->slot, id, frame->off_panel & bit ? USER_EVENT_CANCEL : 0);
    }
    for (unsigned id = 0; id < USER_TOUCH_CONTACT_MAX && touch.owner == (int)p->slot; ++id) {
        unsigned bit = 1u << id;
        if (!(frame->active & bit)) continue;
        bool captured = (touch.captured & bit) != 0;
        if (!captured && (previous & bit)) continue; /* Already down outside this surface. */
        struct pointer_event point = logical_pointer(&(struct pointer_event){
            .x = frame->points[id].x, .y = frame->points[id].y
        });
        if (!in_surface(p, &point)) {
            if (captured) end_touch(p->slot, id, USER_EVENT_CANCEL);
            continue;
        }
        struct touch_point local = {point.x, point.y - SURFACE_TOP};
        if (captured && local.x == touch.points[id].x && local.y == touch.points[id].y) continue;
        if (!captured) touch.starts[id] = local;
        touch.points[id] = local;
        touch.captured |= bit;
        enqueue_touch(p->slot, id, USER_EVENT_DOWN | (captured ? 0 : USER_EVENT_TOUCH_BEGIN));
        if (!captured && touch.owner == (int)p->slot) credit_tap(p);
    }
}

void page_host_touch(const struct touch_frame *frame, const struct pointer_event *primary) {
    bool press = primary && primary->down && !primary->cancelled && !touch.primary_down;
    if (primary) touch.primary_down = primary->down && !primary->cancelled;
    uint16_t previous = touch.present;
    bool report = frame->state == TOUCH_FRAME_REPORT;
    bool idle = frame->state == TOUCH_FRAME_IDLE;
    if (report) touch.present = frame->active | frame->off_panel;
    if (idle) touch.present = 0;
    if ((report || idle) && !touch.present) touch.primary_down = false;

    struct page *p = multitouch_page();
    if (!touch.raw && p && press && !previous && report && frame->active) {
        struct pointer_event point = logical_pointer(primary);
        if (in_surface(p, &point)) {
            touch.raw = true;
            touch.owner = (int)p->slot;
        }
    }
    if (!touch.raw) {
        if (!p && frame->state == TOUCH_FRAME_NONE) touch.present = 0;
        if (primary) page_host_input(primary);
        return;
    }

    if (frame->state == TOUCH_FRAME_LOST || idle)
        cancel_touches();
    else if (report && p && touch.owner == (int)p->slot)
        route_contacts(p, frame, previous);
    if ((report || idle) && !touch.present) {
        touch.raw = false;
        forget_touches(touch.owner);
    }
}

void page_host_remote_pointer(const struct pointer_event *point, int32_t wheel) {
    if (!display || !screen_active) return;
    (void)desktop_pointer(point);
    if (wheel) desktop_wheel(point, 0, wheel);
}

void page_host_remote_key(const struct user_event *event) {
    /* A release always: the page saw the key go down. */
    if (screen_active || !(event->flags & USER_EVENT_DOWN)) page_host_keyboard(event);
}

/* The pointer at a point of the desktop. */
static bool desktop_pointer(const struct pointer_event *event) {
    bool release = pressed && !event->down && !event->cancelled,
         press = !pressed && event->down && !event->cancelled;
    int toolbar = header_hit(event->x, event->y);
    if (press) {
        toolbar_press = toolbar;
        /* CLOSE takes the page's focus at once, HOME on release. */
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
        int hit = -1;
        if (event->y >= launcher_top()) hit = launcher_hit(event->x, event->y);
        else if (event->y >= system_top() && event->y < system_top() + CONTROL_HEIGHT) {
            if (in_button(event->x, SHELL_X)) hit = ACTION_SHELL;
            else if (in_button(event->x, UPDATE_X)) hit = ACTION_UPDATE;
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
                hit >= ACTION_APP && hit < ACTION_PAGE ? app_at(dock_first() + (unsigned)(hit - ACTION_APP)) : 0;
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
            app_at(dock_first() + (unsigned)(hit - ACTION_APP)) != pressed_app)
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
    if (!in_surface(p, event)) {
        cancel_pointer(selected);
        if (release && toolbar >= 0 && toolbar == toolbar_press) browser_action((unsigned)toolbar);
        if (!event->down) toolbar_press = -1;
        return true;
    }
    if (release) toolbar_press = -1;
    if (press) {
        set_focus(selected);
        pointer_owner = (int)selected;
        credit_tap(p);
    }
    /* A drag cannot migrate out of trusted controls or another page. */
    if ((event->down || release) && pointer_owner != (int)selected) return true;
    enqueue(selected, (struct user_event){.type = USER_EVENT_POINTER,
                                          .flags = event->down ? USER_EVENT_DOWN : 0,
                                          .modifiers = current_modifiers,
                                          .code = press     ? 1u
                                                  : release ? 2u
                                                            : 0u,
                                          .x = event->x,
                                          .y = event->y - SURFACE_TOP});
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
    if (point->cancelled || (!dx && !dy) || point->x >= screen_width || point->y < SURFACE_TOP ||
        point->y >= SURFACE_TOP + page(selected)->viewport)
        return;
    enqueue(selected, (struct user_event){.type = USER_EVENT_WHEEL,
                                          .modifiers = current_modifiers,
                                          .x = point->x,
                                          .y = point->y - SURFACE_TOP,
                                          .delta_x = dx,
                                          .delta_y = dy});
}

void page_host_home(void) {
    if (display) browser_panel(true);
}

void page_host_keyboard(const struct user_event *event) {
    if (!display || !event) return;
    if (event->type == USER_EVENT_RESET) {
        soft_cancel();
        pointer_owner = -1;
        forget_touches(touch.owner);
        dirty = true;
        current_modifiers = 0;
        memset(key_owners, 0xff, sizeof(key_owners));
        for (struct page *p = pages; p; p = p->next) {
            p->count = p->head = 0;
            enqueue(p->slot, focus_event(p->slot, USER_EVENT_RESET));
        }
        return;
    }
    if (event->type != USER_EVENT_KEY || event->code >= 256) return;
    current_modifiers = event->modifiers;
    /* Shortcuts take only a fresh press, which then belongs to no page: its
     * repeats and release go nowhere. Keys pressed before a modifier keep
     * their owner, so a page still sees the release of a key it saw go down. */
    bool press = (event->flags & (USER_EVENT_DOWN | USER_EVENT_REPEAT)) == USER_EVENT_DOWN,
         ctrl = event->modifiers & USER_KEY_CTRL;
    /* QEMU has no phone Home key: a keyboard's Home page key, or Alt+Home. */
    bool alt = event->modifiers & USER_KEY_ALT;
    if (press && (event->code == 172 || (event->code == 102 && alt))) {
        key_owners[event->code] = -1;
        page_host_home();
        return;
    }
    /* A keyboard's Volume Down and Up (PCs, QEMU), a step a press and a
     * repeat, as the devices' buttons step theirs. */
    if ((event->code == 114 || event->code == 115) && (event->flags & USER_EVENT_DOWN)) {
        key_owners[event->code] = -1;
        page_host_volume(audio_volume_step(event->code == 115 ? 1 : -1), AUDIO_VOLUME_STEPS, false);
        return;
    }
    if (desktop_wifi_visible()) {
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
    if (press && ctrl && event->code == 15) {
        key_owners[event->code] = -1;
        struct page *p = page(selected);
        if (p) page_host_select(p->next ? p->next->slot : pages->slot);
        return;
    }
    if (event->flags & USER_EVENT_DOWN) {
        if (!(event->flags & USER_EVENT_REPEAT)) key_owners[event->code] = focused;
        if (focused >= 0 && key_owners[event->code] == focused) enqueue(focused, *event);
    } else {
        if (focused >= 0 && key_owners[event->code] == focused) enqueue(focused, *event);
        key_owners[event->code] = -1;
    }
}

unsigned page_host_surface_width(void) { return screen_width; }

/* The rows of the page's surface in view: those above the touch keyboard,
 * or none while the surface is not on screen. */
static unsigned surface_rows(const struct page *p) {
    return display && screen_active && p->slot == selected && !panel ? p->viewport : 0;
}

bool page_host_on_screen(unsigned slot) {
    const struct page *p = page(slot);
    return p && surface_rows(p);
}

static bool surface_changed(const struct page *p) {
    return !p->surface_told || p->surface_rows != surface_rows(p);
}

void page_host_screen_active(bool active) {
    if (!active) {
        struct page *p = multitouch_page();
        if (p) {
            /* Standby can end and start visibility between two event reads.
             * Leave an explicit input reset ahead of any post-wake input. */
            touch.raw |= touch.present != 0;
            reset_page_input(p);
        } else {
            cancel_touches();
        }
        touch.primary_down = false;
        if (!touch.raw) touch.present = 0;
    }
    screen_active = active;
    if (active) dirty = true;
}

static void page_damage(struct user_surface_rect r) {
    if (!web_damage.right) web_damage.left = r.x, web_damage.top = r.y;
    if (r.x < web_damage.left) web_damage.left = r.x;
    if (r.y < web_damage.top) web_damage.top = r.y;
    if (r.x + r.width > web_damage.right) web_damage.right = r.x + r.width;
    if (r.y + r.height > web_damage.bottom) web_damage.bottom = r.y + r.height;
}

int32_t page_host_surface_present(unsigned slot, const struct vm_space *space,
                                  const struct user_surface_frame *frame) {
    struct page *p = page(slot);
    if (!display || !p || !frame || frame->count > USER_SURFACE_RECT_MAX) return USER_EINVAL;
    /* Neither a scroll nor rectangles: the whole surface. */
    struct user_surface_frame whole;
    const struct user_surface_frame *f = frame;
    if (!f->count && !f->scroll.rect.width) {
        whole = *frame;
        whole.count = 1;
        whole.rects[0] = (struct user_surface_rect){0, 0, screen_width, USER_SURFACE_HEIGHT};
        f = &whole;
    }
    const struct user_surface_scroll *s = &f->scroll;
    bool scrolling = s->rect.width != 0;
    if (scrolling ? !pixel_scroll_valid(s, screen_width)
                  : (s->rect.x || s->rect.y || s->rect.height || s->dx || s->dy))
        return USER_EINVAL;
    for (unsigned i = 0; i < f->count; ++i)
        if (!pixel_rect_valid(f->rects[i], screen_width)) return USER_EINVAL;
    if (!p->ready &&
        (scrolling || f->count != 1 || f->rects[0].x || f->rects[0].y ||
         f->rects[0].width != screen_width || f->rects[0].height != USER_SURFACE_HEIGHT))
        return USER_EINVAL;
    /* All rows of all patches must be readable before even the retained scroll
     * is applied. VM operations and this copy are serialized on the boot CPU. */
    for (unsigned i = 0; i < f->count; ++i) {
        struct user_surface_rect r = f->rects[i];
        uint32_t end = ((r.y + r.height - 1) * screen_width + r.x + r.width) * 4;
        if (f->pixels > (user_ptr)-1 - (end - 1)) return USER_EFAULT;
        for (unsigned y = r.y; y < r.y + r.height; ++y)
            if (!vm_accessible(space, f->pixels + (y * screen_width + r.x) * 4, r.width * 4,
                               VM_READ))
                return USER_EFAULT;
    }
    if (scrolling) {
        struct user_surface_rect src, dst;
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
        struct user_surface_rect r = f->rects[i];
        for (unsigned y = r.y; y < r.y + r.height; ++y)
            if (!vm_copy_from_user(space, p->pixels + y * screen_width + r.x,
                                   f->pixels + (y * screen_width + r.x) * 4, r.width * 4))
                return USER_EFAULT;
    }
    p->ready = true;
    /* The page the composition shows: page_host_render takes its damage. */
    if (slot != selected || panel) return 0;
    presented_us = time_us();
    if (scrolling) {
        presented(slot, s);
        page_damage(s->rect);
    }
    for (unsigned i = 0; i < f->count; ++i) page_damage(f->rects[i]);
    if (f->count) presented(slot, 0);
    return 0;
}

static bool event_pending(const struct page *p) {
    return p && (p->count || surface_changed(p) || (p->command.action && !p->command_told));
}

bool page_host_event_pending(unsigned slot) { return event_pending(page(slot)); }

int32_t page_host_event_read(unsigned slot, const struct vm_space *space, user_ptr address,
                             uint32_t count) {
    struct page *p = page(slot);
    if (!count) return USER_EINVAL;
    /* Asked on every loop turn for a thread that waits: nothing first. */
    if (!event_pending(p)) return 0;
    uint32_t done = 0;
    for (; done < count; ++done) {
        struct user_event event;
        user_ptr at = address + (user_ptr)done * sizeof(event);
        if (!vm_accessible(space, at, sizeof(event), VM_WRITE)) break;
        /* What the surface has become and a command that waits are no part
         * of the queue, which may overflow: the process learns them here. */
        if (surface_changed(p)) {
            p->surface_told = true;
            p->surface_rows = surface_rows(p);
            event = (struct user_event){.type = USER_EVENT_SURFACE,
                                        .x = (int32_t)screen_width,
                                        .y = (int32_t)p->surface_rows};
        } else if (p->command.action && !p->command_told) {
            p->command_told = true;
            event = (struct user_event){.type = USER_EVENT_COMMAND};
        } else if (p->count) {
            event = p->events[p->head];
            p->head = (p->head + 1) % EVENT_COUNT;
            --p->count;
        } else return (int32_t)done;
        if (!vm_copy_to_user(space, at, &event, sizeof(event))) break;
    }
    return done ? (int32_t)done : USER_EFAULT;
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
    if (notice_slot == slot) notice_until = 0;
    forget_touches((int)slot);
    struct page *p = *link;
    *link = p->next;
    view_closed(slot);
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
 * most often the one in use, as it is the one asking. So below PAGES_SHORT
 * free pages the web page shown least recently, a silent one first, never
 * the one on screen nor an app, gives its memory back: its process ends,
 * and its entry stays in the list, starting it again at its address when
 * opened. A page that published no address (one too long to keep) would
 * come back blank, so it stays. One at a time, and none while a stopped
 * process's memory is still coming back. */
static void park_for_memory(void) {
    struct page *on_screen = page(selected);
    if (on_screen) on_screen->shown = loop_time_us();
    if (pages_available() >= PAGES_SHORT || process_reclaiming()) return;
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
        struct page **link = &pages;
        while (*link && (*link)->slot < slot) link = &(*link)->next;
        p->next = *link;
        *link = p;
    }
    view_closed(slot); /* A new process lifetime must not reuse old pixels. */
    forget_touches((int)slot);
    p->app = app;
    p->viewport = USER_SURFACE_HEIGHT;
    p->ready = p->parked = false;
    p->surface_told = false; /* a surface event starts the new process */
    p->shown = loop_time_us();
    p->head = p->count = 0;
    p->keyboard_wanted = false;
    p->multitouch = false;
    p->taps = 0;
    p->tap_until = 0;
    enqueue(slot, focus_event(slot, USER_EVENT_FOCUS));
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
    browser_message = !app                 ? "UNABLE TO START PAGE / CHECK MEMORY"
                      : app == apps_shell() ? "UNABLE TO START SHELL / CHECK MEMORY"
                      : app->system         ? "UNABLE TO START UPDATE / CHECK MEMORY"
                                            : "UNABLE TO START APP / CHECK MEMORY";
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
    char text[USER_BROWSER_URL_MAX + 1];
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
    device_status(DEVICE_USB_HOST, "USB DEVICE FAILED: ", error);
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
    p->command_told = false;
    return true;
}

static bool is_control(char c) { return (unsigned char)c < 32 || c == 127; }

static bool has_controls(const char *text) {
    for (; *text; ++text)
        if (is_control(*text)) return true;
    return false;
}

/* Text for the top bar: control characters show as spaces. */
static void blank_controls(char *text) {
    for (; *text; ++text)
        if (is_control(*text)) *text = ' ';
}

int32_t page_host_browser_state(unsigned slot, const struct user_browser_state *state) {
    struct page *p = page(slot);
    if (!display || !p) return USER_ENODEV;
    if (!state || !memchr(state->url, 0, sizeof(state->url)) ||
        !memchr(state->title, 0, sizeof(state->title)))
        return USER_EINVAL;
    if (has_controls(state->url)) return USER_EINVAL;
    if (memcmp(&p->browser, state, sizeof(*state))) {
        p->browser = *state;
        blank_controls(p->browser.title);
        if (panel) dirty = true;
        else if (slot == selected) title_damage();
    }
    return 0;
}

/* The system's one clipboard, as the last process set it, in pages of its
 * own. */
static char *clipboard;
static size_t clipboard_length;

static unsigned clipboard_pages(size_t length) {
    return (unsigned)((length + PAGE_SIZE - 1) / PAGE_SIZE);
}

int32_t page_host_clipboard_write(const struct vm_space *space, user_ptr text, size_t length) {
    if (length > USER_CLIPBOARD_MAX) return USER_EINVAL;
    char *copy = 0;
    if (length) {
        if (!(copy = vm_cpu_alloc(clipboard_pages(length)))) return USER_ENOMEM;
        if (!vm_copy_from_user(space, copy, text, length)) {
            vm_cpu_free(copy, clipboard_pages(length));
            return USER_EFAULT;
        }
    }
    if (clipboard) vm_cpu_free(clipboard, clipboard_pages(clipboard_length));
    clipboard = copy;
    clipboard_length = length;
    return 0;
}

int32_t page_host_clipboard_read(const struct vm_space *space, user_ptr buffer, size_t size) {
    size_t count = size < clipboard_length ? size : clipboard_length;
    if (count && !vm_copy_to_user(space, buffer, clipboard, count)) return USER_EFAULT;
    return (int32_t)clipboard_length;
}

int32_t page_host_browser_notice(unsigned slot, const char *text, size_t length) {
    if (!display || !page(slot)) return USER_ENODEV;
    if (!length || length > USER_BROWSER_TITLE_MAX) return USER_EINVAL;
    memcpy(notice, text, length);
    notice[length] = 0;
    blank_controls(notice);
    notice_slot = slot;
    notice_until = time_us() + NOTICE_SHOWN_US;
    title_damage();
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
static bool navigate_address(const char *text, char out[USER_BROWSER_URL_MAX + 1]) {
    const char *start = text;
    while (*start == ' ') ++start;
    size_t length = strlen(start);
    while (length && start[length - 1] == ' ') --length;
    if (!length) return false;
    bool absolute =
        address_prefix(start, "https://", length) || address_prefix(start, "http://", length) ||
        (length == 11 && address_prefix(start, "about:", length) && !memcmp(start + 6, "blank", 5));
    unsigned prefix = absolute ? 0 : 8;
    if (length + prefix > USER_BROWSER_URL_MAX) return false;
    for (size_t i = 0; i < length; ++i)
        if (is_control(start[i]) || start[i] == ' ') return false;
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

/* One instance of each app or system program: its button shows the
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
        if (app == apps_shell())
            browser_message = memory ? "NOT ENOUGH MEMORY TO OPEN SHELL" : "SHELL UNAVAILABLE";
        else if (app->system)
            browser_message = memory ? "NOT ENOUGH MEMORY TO OPEN UPDATE" : "UPDATE UNAVAILABLE";
        else browser_message = memory ? "NOT ENOUGH MEMORY TO OPEN APP" : "APP UNAVAILABLE";
        dirty = true;
        return;
    }
    page_host_select((unsigned)slot);
}

static void launch_app(unsigned index) {
    const struct app *app = app_at(dock_first() + index);
    if (app && app->runnable) open_app(app);
}

static void browser_action(unsigned action) {
    if (action == ACTION_NOTICE) {
        notice_until = 0;
        if (!page_host_select(notice_slot)) title_damage();
        return;
    }
    if (action >= ACTION_PAGE) {
        page_host_select(action - ACTION_PAGE);
        return;
    }
    if (action >= ACTION_APP) {
        launch_app(action - ACTION_APP);
        return;
    }
    if (action == ACTION_DOCK_BACK || action == ACTION_DOCK_NEXT) {
        struct dock_row row = dock_row();
        if (action == ACTION_DOCK_NEXT && row.next) dock_offset += DOCK_SLOTS;
        if (action == ACTION_DOCK_BACK && row.back) dock_offset -= DOCK_SLOTS;
        dirty = true;
        return;
    }
    if (action == ACTION_UPDATE || action == ACTION_SHELL) {
        const struct app *program = action == ACTION_SHELL ? apps_shell() : apps_update();
        if (program) open_app(program);
        else {
            browser_message = action == ACTION_SHELL ? "SHELL UNAVAILABLE" : "UPDATE UNAVAILABLE";
            dirty = true;
        }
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
    if (action != ACTION_OPEN) return;
    char target[USER_BROWSER_URL_MAX + 1];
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
    navigate(p, url);
    strcpy(p->browser.url, url);
    p->browser.title[0] = 0;
    page_host_select((unsigned)slot);
    return slot;
}

/* A link to a new window, or a script's window: only the page in view opens
 * one, so that pages out of sight can't fill the desktop. */
int32_t page_host_browser_open(unsigned slot, const struct user_browser_command *command) {
    if (!display || !page(slot)) return USER_ENODEV;
    if (command->action != USER_BROWSER_NAVIGATE ||
        !memchr(command->url, 0, sizeof(command->url)) ||
        (memcmp(command->url, "http://", 7) && memcmp(command->url, "https://", 8)))
        return USER_EINVAL;
    if (has_controls(command->url)) return USER_EINVAL;
    if (panel || slot != selected) return USER_EBUSY;
    int32_t opened = open_url(command->url);
    return opened < 0 ? opened : 0;
}

static void address_key(const struct user_event *event, char text) {
    if (!(event->flags & USER_EVENT_DOWN)) return;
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
    if (event->code == 30 && (event->modifiers & USER_KEY_CTRL)) {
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
            address_length < USER_BROWSER_URL_MAX) {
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
    int left = (int)x + DESKTOP_INSET, top = (int)y + (CONTROL_HEIGHT - 16) / 2,
        shown = gfx_text_width(text, 2);
    gfx_rect(screen, (int)x, (int)y, (int)width, CONTROL_HEIGHT, DESKTOP_TEXT);
    if (selected && shown) gfx_rect(screen, left - 2, top - 4, shown + 4, 24, 0xb7eddf);
    gfx_text(screen, left, top, text, 2, DESKTOP_BACKGROUND);
    if ((!selected || !shown) && cursor >= 0)
        gfx_rect(screen, left + cursor * 12, top - 4, 2, 24, DESKTOP_BACKGROUND);
}

/* The address, scrolled to keep the cursor in view; selected and with a
 * cursor only while edited. */
static void address_render(struct framebuffer *screen) {
    unsigned shown = address_chars();
    if (address_cursor < address_offset) address_offset = address_cursor;
    if (address_cursor > address_offset + shown - 1) address_offset = address_cursor - (shown - 1);
    char line[USER_SURFACE_WIDTH_MAX / 12 + 1];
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
    desktop_button(screen, x, y, width, text, DESKTOP_BUTTON, DESKTOP_TEXT);
    if (marked)
        gfx_rect(screen, x + (width - 48) / 2, y + CONTROL_HEIGHT - 4, 48, 3, DESKTOP_ACCENT);
}

void page_host_card(struct framebuffer *screen, unsigned x, unsigned y, unsigned width,
                    const char *title, const char *detail, bool dim) {
    gfx_rect(screen, x, y, width, CARD_HEIGHT, dim ? DESKTOP_DISABLED : DESKTOP_BUTTON);
    unsigned room = width - 2 * DESKTOP_INSET;
    gfx_text_within(screen, x + DESKTOP_INSET, y + 10, title, 2,
                    dim ? DESKTOP_MUTED : DESKTOP_TEXT, room);
    gfx_text_within(screen, x + DESKTOP_INSET, y + 35, detail, 1, DESKTOP_MUTED, room);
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

static void dock_arrow(struct framebuffer *screen, unsigned x, unsigned y, const char *label,
                       bool enabled) {
    gfx_rect(screen, x, y, DOCK_ARROW, APP_BUTTON, enabled ? 0x31515c : 0x283940);
    gfx_text(screen, x + (DOCK_ARROW - gfx_text_width(label, 3)) / 2,
             y + (APP_BUTTON - 7 * 3) / 2, label, 3, enabled ? 0xf1f5f6 : 0x90a1a8);
}

static void launcher_render(struct framebuffer *screen) {
    unsigned top = launcher_top(), band = band_top();
    gfx_rect(screen, 0, (int)band, (int)screen_width, (int)(SCREEN_HEIGHT - band), 0x1c2c35);
    page_host_button(screen, SHELL_X, system_top(), BUTTON_WIDTH, "SHELL", running(apps_shell()));
    page_host_button(screen, UPDATE_X, system_top(), BUTTON_WIDTH, "UPDATE",
                     running(apps_update()));
    struct dock_row row = dock_row();
    if (row.back || row.next) {
        dock_arrow(screen, DESKTOP_MARGIN, top, "<", row.back);
        dock_arrow(screen, next_arrow_x(), top, ">", row.next);
    }
    static const uint32_t colors[] = {0x285f78, 0x17695f, 0x73548c, 0x885238, 0x355996};
    const struct app *app = app_at(row.first);
    for (unsigned i = 0; app && i < DOCK_SLOTS; ++i, app = app->next) {
        int x = (int)(row.left + i * row.pitch), y = (int)top;
        unsigned hue = 0;
        for (const char *p = app->id; *p; ++p) hue = hue * 31 + *p;
        uint32_t color = app->runnable ? colors[hue % (sizeof(colors) / sizeof(*colors))] : 0x36464d;
        uint32_t ink = app->runnable ? 0xf1f5f6 : 0x90a1a8;
        char glyph[] = {app->icon, 0};
        gfx_rect(screen, x, y, row.width, APP_BUTTON, app->runnable ? 0x31515c : 0x283940);
        gfx_rect(screen, x + (row.width - APP_ICON_SIZE) / 2, y + 5, APP_ICON_SIZE, APP_ICON_SIZE, color);
        gfx_text(screen, x + (row.width - gfx_text_width(glyph, 6)) / 2, y + 8, glyph, 6, ink);
        unsigned label = gfx_text_width(app->name, 1);
        if (label <= row.width)
            gfx_text(screen, x + (row.width - label) / 2, y + 56, app->name, 1, ink);
        else
            gfx_text_within(screen, x + (row.width % 6) / 2, y + 56, app->name, 1, ink, row.width);
        if (running(app)) gfx_rect(screen, x + (row.width - 24) / 2, y + 67, 24, 3, 0x61e0bd);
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

/* The top bar's place between the buttons and the clock: a page's notice
 * while it lasts, in green; else over a page its title, else its address,
 * or the app's name, and on the desktop its status lines. */
static unsigned title_left(void) { return HOME_X + BUTTON_WIDTH + DESKTOP_SPACE; }

static unsigned title_right(void) { return status_left() - 8; }

static void desktop_status_render(struct framebuffer *);

static void title_render(struct framebuffer *screen, unsigned x, unsigned y) {
    (void)x;
    (void)y;
    unsigned left = title_left(), right = title_right();
    struct page *p = page(selected);
    if (right <= left) return;
    gfx_rect(screen, (int)left, 0, (int)(right - left), SURFACE_TOP, 0x17232c);
    if (notice_until) gfx_text_within(screen, (int)left, 17, notice, 2, 0x61e0bd, right - left);
    else if (panel) {
        if (!desktop_wifi_visible()) desktop_status_render(screen);
    } else if (p) {
        const char *text = p->app                ? p->app->name
                           : p->browser.title[0] ? p->browser.title
                                                 : p->browser.url;
        gfx_text_within(screen, (int)left, 17, text, 2, 0xb9c9d0, right - left);
    }
}

static void title_damage(void) {
    if (title_right() > title_left())
        page_host_redraw_region(title_left(), 0, title_right() - title_left(), SURFACE_TOP,
                                title_render);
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
    int y = (int)(SURFACE_TOP - 7 - (count - first - 1) * PITCH) / 2;
    for (unsigned i = first; i < count; ++i, y += PITCH)
        gfx_text_within(screen, (int)left, y, lines[i], 1, i < notes ? 0xb9c9d0 : 0x61e0bd,
                        right - left);
}

static void page_header_render(struct framebuffer *screen, unsigned x, unsigned y) {
    (void)x;
    (void)y;
    gfx_rect(screen, 0, 0, (int)status_left(), SURFACE_TOP, 0x17232c);
    if (panel) {
        /* A label centred in the first place, not a button. */
        gfx_text(screen, SOS2_X + (BUTTON_WIDTH - gfx_text_width("SOS2", 2)) / 2,
                 HEADER_Y + (CONTROL_HEIGHT - 16) / 2, "SOS2", 2, 0xf1f5f6);
        if (!desktop_wifi_visible()) {
            header_button(screen, WIFI_X, "WI-FI");
            title_render(screen, 0, 0);
            return;
        }
    } else header_button(screen, CLOSE_X, "CLOSE");
    header_button(screen, HOME_X, "HOME");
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
    gfx_rect(screen, (int)status_left(), 0, STATUS_WIDTH, SURFACE_TOP, 0x17232c);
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
        page_host_redraw_region(status_left(), 0, STATUS_WIDTH, SURFACE_TOP, status_render);
    }
    if (notice_until && now >= notice_until) {
        notice_until = 0;
        title_damage();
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
        page_host_redraw_region(status_left(), 0, STATUS_WIDTH, SURFACE_TOP, status_render);
    }
}

void page_host_volume(unsigned level, unsigned steps, bool headphones) {
    volume_level = level;
    volume_steps = steps ? steps : 1;
    volume_headphones = headphones;
    volume_until = time_us() + VOLUME_SHOWN_US;
    page_host_redraw_region(status_left(), 0, STATUS_WIDTH, SURFACE_TOP, status_render);
}

static void browser_render(struct framebuffer *screen) {
    if (!panel) return;
    if (desktop_wifi_visible()) {
        desktop_wifi_render(screen);
        return;
    }
    gfx_rect(screen, 0, SURFACE_TOP, (int)screen_width, USER_SURFACE_HEIGHT, 0x17232c);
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
    (void)display_draw_region(display, &composition, web_pass.left, web_pass.next + SURFACE_TOP,
                              web_pass.width, end - web_pass.next);
    web_pass.next = end;
    if (end == web_pass.bottom) {
        bool page = presents_take(&pass_presents);
        display_show_region(display, &composition, web_pass.left, web_pass.top + SURFACE_TOP,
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
    /* A page no longer shown: what it presented will not be. */
    if (panel || presents.slot != selected) presents_take(&presents);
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
    struct page *visible_page = panel ? 0 : page(selected);
    if (!dirty || (frame_presented && holding_control)) {
        /* Damage that comes during a pass waits for the next. */
        if (web_damage.right && web_pass.next >= web_pass.bottom) {
            unsigned height = visible_page ? visible_page->viewport : 0;
            unsigned bottom = web_damage.bottom < height ? web_damage.bottom : height;
            if (visible_page && visible_page->ready && web_damage.top < bottom) {
                unsigned x = web_damage.left, width = web_damage.right - x;
                for (unsigned row = web_damage.top; row < bottom; ++row)
                    memcpy(composition_pixels + (row + SURFACE_TOP) * screen_width + x,
                           visible_page->pixels + row * screen_width + x, width * 4);
                web_pass = (__typeof__(web_pass)){x, width, web_damage.top, web_damage.top, bottom};
                /* A remote viewer moves a scroll's pixels too, if all of
                 * them show (none under the keyboard). */
                if (presents.scrolled && !presents.mixed &&
                    presents.scroll.rect.y + presents.scroll.rect.height <= height)
                    remote_desktop_scroll(&presents.scroll, SURFACE_TOP);
                pass_presents = presents;
                pass_presented_us = presented_us;
            }
            web_damage.right = web_damage.bottom = 0;
            /* Damage the composition did not take is not shown. */
            presents_take(&presents);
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
    struct framebuffer *physical = display;
    struct framebuffer *display = &composition;
    gfx_rect(display, 0, 0, (int)screen_width, SCREEN_HEIGHT, 0x17232c);
    page_header_render(display, 0, 0);
    if (!panel) {
        struct page *p = page(selected);
        if (p && p->ready) {
            struct framebuffer page_frame = {.pixels = p->pixels,
                                             .width = screen_width,
                                             .height = p->viewport,
                                             .stride = screen_width * 4,
                                             .format = PIXEL_XRGB8888};
            struct framebuffer target = *display;
            target.pixels = (unsigned char *)display->pixels + SURFACE_TOP * display->stride;
            target.width = screen_width;
            target.height = p->viewport;
            (void)gfx_present(&target, &page_frame);
        } else {
            gfx_rect(display, 0, SURFACE_TOP, (int)screen_width, USER_SURFACE_HEIGHT, 0xf5f1e8);
            gfx_text(display, 40, 140, "LOADING PAGE...", 2, 0x17232c);
        }
    }
    status_render(display, status_left(), 0);
    browser_render(display);
    screen_keyboard_render(&keyboard, display, 0, 0);
    /* The pass this replaces, and the page's pixels composed whole. */
    presents_take(&pass_presents);
    bool page = presents_take(&presents);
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
