#include "page_host.h"
#include "audio.h"
#include "platform.h"
#include "screen_keyboard.h"
#include "process.h"
#include "desktop_remote.h"
#include "desktop_wifi.h"
#include "remote_desktop.h"
#include "system_clock.h"
#include "battery.h"
#include "board.h"
#include "display.h"
#include "pixel_frame.h"
#include "apps.h"
#include "haptics.h"

/* The desktop owns focus and bounded event queues as well as presentation. */
#define EVENT_COUNT 128u

struct page {
    struct page *next;
    unsigned slot, head, count, viewport;
    uint32_t width, height; /* its surface's pixels (page_host_surface_size) */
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
    unsigned shell_number; /* stable for the lifetime of this local Shell */
    /* parked: its process gave its memory back (park_for_memory), and
     * opening it starts it again at browser.url. shown: when it was last on
     * screen. */
    bool parked;
    uint64_t shown;
    struct user_event events[EVENT_COUNT];
    struct user_browser_state browser;
    struct user_browser_command command;
    /* The surface block of the process that last presented, which the
     * desktop holds while it may show it (include/vm.h), or 0; its pixels,
     * width by height, which that process maps read-only. The surface's rows
     * begin at their row start and wrap (page_row), so that a scroll of the
     * whole surface moves only the start (page_host_surface_present). */
    unsigned surface;
    uint32_t *pixels;
    unsigned start;
};

/* The desktop's columns, the screen's shape at SCREEN_HEIGHT rows
 * (display_screen_width), which it lays out in. Cached: row loops read it. */
static unsigned screen_width __attribute__((section(".cpu_private")));

static unsigned page_pages(void) {
    return (unsigned)((sizeof(struct page) + PAGE_SIZE - 1) / PAGE_SIZE);
}

/* The page shows its pixels no longer: the block may go. */
static void drop_surface(struct page *p) {
    if (p->surface) vm_surface_hold(p->surface, false);
    p->surface = 0;
    p->pixels = 0;
    p->start = 0;
}

/* Row y of the page's surface, in its pixels. */
static uint32_t *page_row(const struct page *p, unsigned y) {
    return p->pixels + (size_t)gfx_ring_row(y, p->start, p->height) * p->width;
}

static struct page *pages;

static struct page *page(unsigned slot) {
    for (struct page *p = pages; p; p = p->next)
        if (p->slot == slot) return p;
    return 0;
}

enum desktop_list { WEB_LIST, SHELL_DOCK, APP_DOCK, LIST_COUNT };
static unsigned list_page[LIST_COUNT];

/* The two docks share a ten-tile grid. A + follows the visible Shells. */
enum {
    ADDRESS_Y = SURFACE_TOP + DESKTOP_GAP,
    LIST_TOP = ADDRESS_Y + CONTROL_HEIGHT + DESKTOP_SPACE,
    CARD_HEIGHT = PAGE_CARD_HEIGHT,
    CARD_PITCH = PAGE_CARD_PITCH,
    LIST_ROWS = 3,
    LIST_HEIGHT = PAGE_GRID_HEIGHT(LIST_ROWS),
    LIST_BOTTOM = LIST_TOP + LIST_HEIGHT,
    DOCK_SLOTS = 10,
    SHELL_SLOTS = DOCK_SLOTS - 1,
    BAND_TOP = LIST_BOTTOM + DESKTOP_GAP,
    APP_Y = LIST_BOTTOM + DESKTOP_SPACE,
    DOCK_HEIGHT = (SCREEN_HEIGHT - APP_Y - 2 * DESKTOP_SPACE) / 2,
    SHELL_Y = APP_Y + DOCK_HEIGHT + DESKTOP_SPACE,
    TAP_WINDOW_US = 250000,
    TAP_CREDITS = 4,
    VOLUME_SHOWN_US = 2000000,
    NOTICE_SHOWN_US = 5000000
};

static unsigned title_left(void), title_right(void), status_left(void);
static void title_render(struct framebuffer *, unsigned, unsigned);
static void page_header_render(struct framebuffer *, unsigned, unsigned);
static void title_damage(void);
static void notice_damage(void);
static void show_error(const char *text);
static int list_drag_y;
static bool list_dragging;

static struct framebuffer *display;
static bool dirty, pressed;

/* Divide the space between arrows at column boundaries. Rounding affects
 * the widths by at most one pixel and leaves the gaps unchanged. */
static struct page_column grid_column(unsigned column, unsigned columns, unsigned gap) {
    unsigned span = screen_width - 2 * PAGE_GRID_LEFT + gap;
    unsigned start = column * span / columns, end = (column + 1) * span / columns;
    return (struct page_column){PAGE_GRID_LEFT + start, end - start - gap};
}

struct page_column page_host_card_column(unsigned column) {
    return grid_column(column, PAGE_CARD_COLUMNS, DESKTOP_GAP);
}

int page_host_card_at(unsigned x, unsigned y, unsigned top) {
    if (y < top || (y - top) % CARD_PITCH >= CARD_HEIGHT) return -1;
    for (unsigned i = 0; i < PAGE_CARD_COLUMNS; ++i) {
        struct page_column card = page_host_card_column(i);
        if (x >= card.x && x < card.x + card.width)
            return (int)((y - top) / CARD_PITCH * PAGE_CARD_COLUMNS + i);
    }
    return -1;
}

static unsigned arrow_x(bool next) {
    return next ? screen_width - DESKTOP_MARGIN - PAGE_ARROW_WIDTH : DESKTOP_MARGIN;
}

int page_host_arrow_at(unsigned x) {
    if (x >= arrow_x(false) && x < arrow_x(false) + PAGE_ARROW_WIDTH) return -1;
    if (x >= arrow_x(true) && x < arrow_x(true) + PAGE_ARROW_WIDTH) return 1;
    return 0;
}

void page_host_arrows(struct framebuffer *s, unsigned top, unsigned height, bool previous, bool next) {
    for (unsigned i = 0; i < 2; ++i) {
        unsigned x = arrow_x(i != 0);
        bool enabled = i ? next : previous;
        const char *label = i ? ">" : "<";
        gfx_rect(s, x, top, PAGE_ARROW_WIDTH, height, enabled ? DESKTOP_BUTTON : DESKTOP_DISABLED);
        desktop_label(s, x, top, PAGE_ARROW_WIDTH, height, label, 3,
                      enabled ? DESKTOP_TEXT : DESKTOP_MUTED);
    }
}

struct pager {
    unsigned first, count; /* entries on this page */
    bool back, next;
};

static unsigned page_size(enum desktop_list list) {
    if (list == WEB_LIST) return LIST_ROWS * PAGE_CARD_COLUMNS;
    return list == SHELL_DOCK ? SHELL_SLOTS : DOCK_SLOTS;
}

/* Recompute the last page after a close, a failed start or a project removal. */
static struct pager pager(enum desktop_list list) {
    unsigned count = 0, size = page_size(list);
    if (list == APP_DOCK) count = apps_count();
    else {
        for (const struct page *p = pages; p; p = p->next)
            if (list == WEB_LIST ? !p->app : p->shell_number != 0) ++count;
    }
    unsigned last = count ? (count - 1) / size : 0;
    if (list_page[list] > last) list_page[list] = last;
    unsigned n = list_page[list], first = n * size;
    return (struct pager){first, n < last ? size : count - first, n != 0, n < last};
}

static void turn_page(enum desktop_list list, int direction) {
    struct pager row = pager(list);
    if (direction < 0 && row.back) --list_page[list];
    else if (direction > 0 && row.next) ++list_page[list];
    else return;
    dirty = true;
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
static bool entropy_ready;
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
static char *clipboard;
static size_t clipboard_length;
/* CPU-only retained composition: the desktop's screen_width by SCREEN_HEIGHT
 * at sos2.scale= (page_host_init), drawn in the desktop's coordinates
 * (struct framebuffer's columns and rows) at its own pixels. Device queues
 * take their own snapshots; no DMA engine sees this cached surface or the
 * CPU-private section directly. */
static uint32_t composition_pixels[SOS2_DESKTOP_PIXELS]
    __attribute__((aligned(4096), section(".cpu_private")));
_Static_assert(SOS2_DESKTOP_PIXELS >= USER_SURFACE_WIDTH_MAX * SCREEN_HEIGHT, "the widest desktop");
static struct framebuffer composition;
/* The composition's first row of the page area: the desktop's SURFACE_TOP. */
static unsigned composed_top;

/* Pages' and apps' surfaces are the composition's page area (page_host_init).
 * When it is larger than the desktop's, at the screen's own resolution, each
 * shows from its own pixels (display_draw_page), the composition holding a
 * copy for a remote viewer (compose_scaled); else the composition shows it. */
static bool pages_scaled(void) { return composition.height > SCREEN_HEIGHT; }

/* The surface's region x, y, width by height into the composition's page area. */
static void compose(const struct page *p, unsigned x, unsigned y, unsigned width,
                    unsigned height) {
    for (unsigned row = y; row < y + height; ++row)
        memcpy((uint32_t *)((unsigned char *)composition.pixels +
                            (size_t)(composed_top + row) * composition.stride) + x,
               page_row(p, row) + x, (size_t)width * 4);
}
static enum { PANEL_HIDDEN, PANEL_DESKTOP, PANEL_WIFI, PANEL_REMOTE } panel;
static bool address_edit, address_all;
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
static unsigned status_cpu, status_ram;
static bool status_ram_low, monitor_ready;
static uint64_t monitor_at, monitor_user_us, monitor_next;
/* When status_tick next reads the clock and the battery: the clock shows
 * minutes, and both change slowly, so not every turn (that read the timer and
 * divided its time by 60 s in 64 bits). CPU and RAM sample once a second. */
static uint64_t status_next;

enum { STATUS_PERIOD_US = 100000, MONITOR_PERIOD_US = 1000000 };

/* The volume shown until volume_until (0: the battery is). */
static unsigned volume_level, volume_steps;
static bool volume_headphones;
static uint64_t volume_until;

/* Transient notice in the top bar: a page's SYS_BROWSER_NOTICE (green; tap
 * opens notice_slot's page) or a system/desktop error (red; tap dismisses).
 * Before the first frame is shown, notice_pending defers the 5 s countdown
 * until the desktop is actually on screen. */
static char notice[USER_BROWSER_TITLE_MAX + 1];
static unsigned notice_slot = UINT32_MAX;
static uint64_t notice_until;
static bool notice_error, notice_pending;

enum {
    ACTION_ADDRESS = 100,
    ACTION_OPEN,
    ACTION_CLOSE,
    ACTION_WIFI,
    ACTION_REMOTE,
    ACTION_TOGGLE_REMOTE,
    ACTION_UPDATE,
    ACTION_SHELL,
    ACTION_HOME,
    ACTION_NOTICE,
    ACTION_PREVIOUS, /* + desktop_list */
    ACTION_NEXT = ACTION_PREVIOUS + LIST_COUNT,
    ACTION_APP = ACTION_NEXT + LIST_COUNT, /* + tile */
    ACTION_PAGE = ACTION_APP + DOCK_SLOTS /* + slot */
};

enum {
    HEADER_Y = (SURFACE_TOP - CONTROL_HEIGHT) / 2,
    CLOSE_X = DESKTOP_MARGIN,
    HOME_X = CLOSE_X + BUTTON_PITCH
};

/* Place SOS2 and the three desktop buttons in the space left of the status
 * block: first shorten the SOS2 label's space, then omit it and narrow the
 * buttons only if a very narrow display needs to. */
struct desktop_header {
    unsigned wifi, remote, update, width;
};

static struct desktop_header desktop_header(void) {
    unsigned right = title_right();
    unsigned fixed = DESKTOP_MARGIN + 2 * DESKTOP_GAP;
    unsigned room = right > fixed ? right - fixed : 0;
    unsigned w = room / 3 < BUTTON_WIDTH ? room / 3 : BUTTON_WIDTH;
    unsigned logo = room - 3 * w;
    if (logo < 4 * DESKTOP_ADVANCE + DESKTOP_SPACE) logo = 0;
    if (logo > BUTTON_PITCH) logo = BUTTON_PITCH;
    unsigned x = DESKTOP_MARGIN + logo, pitch = w + DESKTOP_GAP;
    return (struct desktop_header){x, x + pitch, x + 2 * pitch, w};
}

static bool notice_overlays_header(void) {
    if (panel != PANEL_DESKTOP || !notice_until || !notice_error) return false;
    unsigned left = title_left(), right = title_right();
    return right <= left || (unsigned)gfx_text_width(notice, 1) > right - left;
}

static unsigned notice_left(void) {
    return notice_overlays_header() ? DESKTOP_MARGIN : title_left();
}

static bool in_button(unsigned x, unsigned left) { return x >= left && x < left + BUTTON_WIDTH; }

static int header_hit(unsigned x, unsigned y) {
    if (notice_until && y < SURFACE_TOP && x >= notice_left() && x < title_right())
        return ACTION_NOTICE;
    if (y < HEADER_Y || y >= HEADER_Y + CONTROL_HEIGHT) return -1;
    if (panel == PANEL_DESKTOP) {
        if (notice_overlays_header()) return -1;
        struct desktop_header bar = desktop_header();
        if (x >= bar.wifi && x < bar.wifi + bar.width) return ACTION_WIFI;
        if (x >= bar.remote && x < bar.remote + bar.width) return ACTION_REMOTE;
        if (x >= bar.update && x < bar.update + bar.width) return ACTION_UPDATE;
        return -1;
    }
    if (!panel && in_button(x, CLOSE_X)) return ACTION_CLOSE;
    return in_button(x, HOME_X) ? ACTION_HOME : -1;
}

/* The address field spans the width but for Open. It never moves. */
static unsigned address_width(void) { return screen_width - 2 * DESKTOP_MARGIN - BUTTON_PITCH; }

static unsigned address_chars(void) {
    return (address_width() - 2 * DESKTOP_INSET) / DESKTOP_ADVANCE;
}

static unsigned open_x(void) { return DESKTOP_MARGIN + address_width() + DESKTOP_GAP; }

/* Only narrow the gaps when ten full-size icons would otherwise not fit. */
static struct page_column dock_column(unsigned tile) {
    unsigned room = screen_width - 2 * PAGE_GRID_LEFT;
    unsigned gap = (room - DOCK_SLOTS * APP_ICON_SIZE) / (DOCK_SLOTS - 1);
    return grid_column(tile, DOCK_SLOTS, gap < DESKTOP_GAP ? gap : DESKTOP_GAP);
}

static int paging_hit(enum desktop_list list, unsigned x) {
    int direction = page_host_arrow_at(x);
    if (!direction) return -1;
    struct pager row = pager(list);
    if (direction < 0 && row.back) return ACTION_PREVIOUS + list;
    if (direction > 0 && row.next) return ACTION_NEXT + list;
    return -1;
}

static const struct app *dock_app(unsigned tile) {
    return app_at(pager(APP_DOCK).first + tile);
}

static int launcher_hit(enum desktop_list list, unsigned x) {
    int arrow = paging_hit(list, x);
    if (arrow >= 0) return arrow;
    unsigned tile;
    for (tile = 0; tile < DOCK_SLOTS; ++tile) {
        struct page_column cell = dock_column(tile);
        if (x >= cell.x && x < cell.x + cell.width) break;
    }
    if (tile == DOCK_SLOTS) return -1;
    if (list == APP_DOCK) {
        const struct app *app = dock_app(tile);
        return app && app->runnable ? ACTION_APP + (int)tile : -1;
    }
    struct pager shells = pager(SHELL_DOCK);
    if (tile == shells.count) return ACTION_SHELL;
    if (tile > shells.count) return -1;
    unsigned index = shells.first + tile;
    for (const struct page *p = pages; p; p = p->next)
        if (p->shell_number && !index--) return ACTION_PAGE + (int)p->slot;
    return -1;
}

static void damage_key(int id) {
    if (id >= 0 && id < 64) keyboard_damage |= UINT64_C(1) << id;
}

/* A point on the screen in the desktop's coordinates: on a turned panel, its
 * row is the desktop's column and its column, from the right, the desktop's
 * row (sdk/include/sos2/graphics.h). Past an edge it lies past the desktop's. */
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
            if (panel == PANEL_WIFI) desktop_wifi_key(key, text);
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
    if (!screen_keyboard_paste(key)) event.modifiers |= current_modifiers;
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
        /* Hiding a desktop field's keyboard leaves the background page alone. */
        if (!panel && page(selected)) page(selected)->keyboard_wanted = false;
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

/* The composition's columns at rows: the screen's own width at its own rows
 * where the page area's shape gives the desktop's columns, as programs
 * reckon them from their surfaces (gfx_layout_columns); else the page area's
 * rows at the desktop's shape, rounded, which give them back. */
static unsigned composed_columns(unsigned rows) {
    unsigned page_rows = rows - gfx_scaled_edge(SURFACE_TOP, rows, SCREEN_HEIGHT);
    if (rows == gfx_height(display) &&
        gfx_layout_columns(gfx_width(display), page_rows, USER_SURFACE_HEIGHT) == screen_width)
        return gfx_width(display);
    return gfx_layout_columns(screen_width, USER_SURFACE_HEIGHT, page_rows);
}

/* The composition's rows at sos2.scale= on the screen: its own (native),
 * or S times SCREEN_HEIGHT, the screen's at most, and as many as
 * SOS2_DESKTOP_PIXELS hold. Short of the screen's, a whole number of tens,
 * so that the header's rows, a tenth, show as the screen's own tenth
 * (page_top, kernel/display.c). */
static unsigned composed_rows(uint32_t scale) {
    unsigned screen_rows = gfx_height(display);
    uint64_t rows = scale == DISPLAY_SCALE_NATIVE
                        ? screen_rows
                        : ((uint64_t)SCREEN_HEIGHT * scale + 500) / 1000;
    if (rows > screen_rows) rows = screen_rows;
    if (rows != screen_rows) rows -= rows % 10;
    while (rows > SCREEN_HEIGHT &&
           (uint64_t)composed_columns((unsigned)rows) * rows > SOS2_DESKTOP_PIXELS)
        rows -= rows % 10 ? rows % 10 : 10;
    return rows > SCREEN_HEIGHT ? (unsigned)rows : SCREEN_HEIGHT;
}

void page_host_init(struct framebuffer *screen, const char *bootargs) {
    while (pages) {
        struct page *next = pages->next;
        drop_surface(pages);
        vm_cpu_free(pages, page_pages());
        pages = next;
    }
    display = screen;
    screen_width = display_screen_width(gfx_width(screen), gfx_height(screen));
    unsigned rows = composed_rows(display_scale(bootargs)), columns = composed_columns(rows);
    composition = (struct framebuffer){.pixels = composition_pixels,
                                       .width = columns,
                                       .height = rows,
                                       .stride = columns * 4,
                                       .format = PIXEL_XRGB8888,
                                       .columns = screen_width,
                                       .rows = SCREEN_HEIGHT};
    composed_top = gfx_scaled_edge(SURFACE_TOP, rows, SCREEN_HEIGHT);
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
    entropy_ready = true;
    address[0] = 0;
    address_length = address_cursor = address_offset = 0;
    memset(list_page, 0, sizeof(list_page));
    list_dragging = false;
    toolbar_press = pointer_owner = soft_owner = focused = -1;
    memset(key_owners, 0xff, sizeof(key_owners));
    screen_keyboard_init(&keyboard, screen_width, SCREEN_HEIGHT);
    keyboard.paste_available = clipboard_length != 0;
    panel = PANEL_DESKTOP;
    touch = (struct touchscreen){.owner = -1};
    address_edit = address_all = false;
    panel_press = -1;
    notice[0] = 0;
    notice_slot = UINT32_MAX;
    notice_until = 0;
    notice_error = false;
    notice_pending = false;
    status_minute = UINT64_MAX;
    status_battery = (struct battery_view){0};
    status_cpu = status_ram = 0;
    status_ram_low = false;
    monitor_ready = false;
    monitor_at = monitor_user_us = monitor_next = 0;
    status_next = 0;
    desktop_wifi_close();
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
        show_error(result == USER_ENODEV ? "BROWSER SERVICES UNAVAILABLE"
                                         : "NOT ENOUGH MEMORY TO OPEN PAGE");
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
    /* Home returns to the group containing the selected page or Shell. */
    if (!p->app || p->shell_number) {
        enum desktop_list list = p->app ? SHELL_DOCK : WEB_LIST;
        unsigned index = 0;
        for (const struct page *q = pages; q != p; q = q->next)
            if (q->app == p->app) ++index;
        list_page[list] = index / page_size(list);
    }
    browser_panel(false);
    return true;
}

static int page_hit(unsigned x, unsigned y) {
    int at = page_host_card_at(x, y, LIST_TOP);
    if (at < 0 || (unsigned)at >= page_size(WEB_LIST)) return -1;
    unsigned index = pager(WEB_LIST).first + (unsigned)at;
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
        /* Keep focus until the action fires. A drag off Close cancels it. */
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
        if (panel == PANEL_WIFI) {
            desktop_wifi_pointer(event, press, release);
            update_keyboard();
            return true;
        }
        unsigned x = event->x, y = event->y;
        int hit = -1;
        if (panel == PANEL_REMOTE) {
            if (desktop_remote_switch_at(x, y)) hit = ACTION_TOGGLE_REMOTE;
        } else if (y >= APP_Y && y < APP_Y + DOCK_HEIGHT) hit = launcher_hit(APP_DOCK, x);
        else if (y >= SHELL_Y && y < SHELL_Y + DOCK_HEIGHT) hit = launcher_hit(SHELL_DOCK, x);
        else if (y >= ADDRESS_Y && y < ADDRESS_Y + CONTROL_HEIGHT) {
            if (x >= DESKTOP_MARGIN && x < DESKTOP_MARGIN + address_width()) hit = ACTION_ADDRESS;
            else if (in_button(x, open_x())) hit = ACTION_OPEN;
        } else if (y >= LIST_TOP && y < LIST_BOTTOM) {
            hit = paging_hit(WEB_LIST, x);
            int slot = page_hit(x, y);
            if (slot >= 0) hit = ACTION_PAGE + slot;
        }
        if (press) {
            panel_press = hit;
            pressed_app =
                hit >= ACTION_APP && hit < ACTION_PAGE ? dock_app((unsigned)(hit - ACTION_APP)) : 0;
            if (hit >= 0 && hit != ACTION_ADDRESS) haptics_tap(); /* a button, not the field */
            list_dragging = panel == PANEL_DESKTOP && y >= LIST_TOP && y < LIST_BOTTOM &&
                            x >= PAGE_GRID_LEFT && x < screen_width - PAGE_GRID_LEFT;
            list_drag_y = (int)event->y;
        }
        if (list_dragging && (event->down || release)) {
            int dy = list_drag_y - (int)event->y;
            if (dy > 12 || dy < -12) {
                panel_press = -1;
                if (dy >= CARD_PITCH || dy <= -CARD_PITCH) {
                    turn_page(WEB_LIST, dy);
                    list_dragging = false;
                }
            }
        }
        if (event->down && hit != panel_press) panel_press = -1;
        if (hit >= ACTION_APP && hit < ACTION_PAGE &&
            dock_app((unsigned)(hit - ACTION_APP)) != pressed_app)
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
        if (panel == PANEL_DESKTOP && !address_edit && dy) {
            enum desktop_list list = point->y >= SHELL_Y ? SHELL_DOCK
                                     : point->y >= APP_Y ? APP_DOCK : WEB_LIST;
            turn_page(list, dy < 0 ? 1 : -1);
        }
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
    /* Volume Down and Up step the active output on each press and repeat. */
    if ((event->code == 114 || event->code == 115) && (event->flags & USER_EVENT_DOWN)) {
        key_owners[event->code] = -1;
        page_host_volume(audio_volume_step(event->code == 115 ? 1 : -1), AUDIO_VOLUME_STEPS,
                         audio_headphones());
        return;
    }
    if (panel == PANEL_WIFI) {
        desktop_wifi_key(event, 0);
        update_keyboard();
        return;
    }
    if (panel == PANEL_REMOTE) return;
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

void page_host_surface_size(uint32_t *width, uint32_t *height) {
    *width = composition.width;
    *height = composition.height - composed_top;
}

/* A scaled page's surface as a framebuffer. */
static struct framebuffer surface_frame(const struct page *p) {
    return (struct framebuffer){.pixels = (void *)p->pixels,
                                .width = p->width,
                                .height = p->height,
                                .stride = p->width * 4,
                                .format = PIXEL_XRGB8888};
}

/* A page's surface rows on screen: those above the touch keyboard, the
 * composition's page rows (which the surface's are) above its first. */
static unsigned shown_rows(const struct page *p) {
    if (p->viewport >= USER_SURFACE_HEIGHT) return p->height;
    return gfx_pixel_y(&composition, SURFACE_TOP + p->viewport) - composed_top;
}

/* For a remote viewer, the desktop's picture of a scaled page: its surface's
 * region x, y, width by height in the composition, above the keyboard. */
static void compose_scaled(const struct page *p, unsigned x, unsigned y, unsigned width,
                           unsigned height) {
    unsigned rows = shown_rows(p);
    if (!remote_desktop_connected() || x >= p->width || y >= rows) return;
    if (width > p->width - x) width = p->width - x;
    if (height > rows - y) height = rows - y;
    compose(p, x, y, width, height);
    remote_desktop_damage(&composition, x, composed_top + y, width, height);
}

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
        /* Boards discard input during standby, including key releases.
         * Reset the focused page even if it doesn't request raw touch. */
        current_modifiers = 0;
        struct page *p = focused >= 0 ? page((unsigned)focused) : 0;
        if (p) {
            if (p->multitouch && touch.present) touch.raw = true;
            reset_page_input(p);
        } else {
            cancel_touches();
        }
        touch.primary_down = false;
        if (!touch.raw) touch.present = 0;
    } else if (!screen_active) {
        monitor_ready = false;
        status_next = 0;
    }
    screen_active = active;
    if (active) dirty = true;
    /* The loop draws nothing in standby, and waking redraws it all: a pass
     * left must not hold the page's frames back until then. */
    else web_pass.next = web_pass.bottom = 0;
}

static void page_damage(struct user_surface_rect r) {
    if (!web_damage.right) web_damage.left = r.x, web_damage.top = r.y;
    if (r.x < web_damage.left) web_damage.left = r.x;
    if (r.y < web_damage.top) web_damage.top = r.y;
    if (r.x + r.width > web_damage.right) web_damage.right = r.x + r.width;
    if (r.y + r.height > web_damage.bottom) web_damage.bottom = r.y + r.height;
}

void page_host_preview_close(struct page *p) {
    if (!p) return;
    drop_surface(p);
    vm_cpu_free(p, page_pages());
}

/* Read only the retained presentation, including its row rotation. Like
 * presentation this runs on CPU 0 without yielding, so a frame cannot tear.
 * Sample the centre of each logical input pixel even on a scaled display. */
int32_t page_host_preview_copy(const struct page *p, const struct vm_space *space, user_ptr rgb) {
    if (!p || !p->ready) return USER_EAGAIN;
    unsigned stride = screen_width * 3;
    if (rgb > (user_ptr)-1 - (stride * USER_SURFACE_HEIGHT - 1)) return USER_EFAULT;
    uint8_t row[USER_SURFACE_WIDTH_MAX * 3];
    for (unsigned y = 0; y < USER_SURFACE_HEIGHT; ++y) {
        unsigned sy = (y * p->height + p->height / 2) / USER_SURFACE_HEIGHT;
        const uint32_t *src = page_row(p, sy);
        unsigned sx = 0, offset = p->width / 2;
        for (unsigned x = 0; x < screen_width; ++x) {
            while (offset >= screen_width) {
                offset -= screen_width;
                ++sx;
            }
            uint32_t color = src[sx];
            row[3 * x] = color >> 16;
            row[3 * x + 1] = color >> 8;
            row[3 * x + 2] = color;
            offset += p->width;
        }
        if (!vm_copy_to_user(space, rgb + y * stride, row, stride)) return USER_EFAULT;
    }
    return 0;
}

int32_t page_host_surface_present(unsigned slot, const struct vm_space *space, unsigned surface,
                                  const struct user_surface_frame *frame, struct page **preview) {
    if (preview && !*preview) {
        *preview = vm_cpu_alloc(page_pages());
        if (!*preview) return USER_ENOMEM;
        memset(*preview, 0, sizeof(**preview));
        page_host_surface_size(&(*preview)->width, &(*preview)->height);
    }
    struct page *p = preview ? *preview : page(slot);
    if (!display || !p || !surface || !frame || frame->count > USER_SURFACE_RECT_MAX)
        return USER_EINVAL;
    /* A pass draws a scaled page's own pixels a band a turn (web_pass_step):
     * a frame waits for its end, so that the screen never shows two. */
    if (slot == selected && !panel && pages_scaled() && web_pass.next < web_pass.bottom)
        return USER_EAGAIN;
    /* A new process's first frame, all of its pixels: its block holds them
     * from now on (the one before, a crashed process's, goes). */
    bool fresh = p->surface != surface;
    uintptr_t base = 0;
    if (fresh &&
        !vm_shared_range(surface, 0,
                         (unsigned)(((size_t)p->width * p->height * 4 + PAGE_SIZE - 1) / PAGE_SIZE),
                         &base))
        return USER_EINVAL;
    /* Neither a scroll nor rectangles: the whole surface. */
    struct user_surface_frame whole;
    const struct user_surface_frame *f = frame;
    if (!f->count && !f->scroll.rect.width) {
        whole = *frame;
        whole.count = 1;
        whole.rects[0] = (struct user_surface_rect){0, 0, p->width, p->height};
        f = &whole;
    }
    const struct user_surface_scroll *s = &f->scroll;
    bool scrolling = s->rect.width != 0;
    const unsigned width = p->width;
    if (scrolling ? !pixel_scroll_valid(s, width, p->height)
                  : (s->rect.x || s->rect.y || s->rect.height || s->dx || s->dy))
        return USER_EINVAL;
    for (unsigned i = 0; i < f->count; ++i)
        if (!pixel_rect_valid(f->rects[i], width, p->height)) return USER_EINVAL;
    if ((fresh || !p->ready) &&
        (scrolling || f->count != 1 || f->rects[0].x || f->rects[0].y ||
         f->rects[0].width != width || f->rects[0].height != p->height))
        return USER_EINVAL;
    /* All rows of all patches must be readable before even the retained scroll
     * is applied. VM operations and this copy are serialized on the boot CPU. */
    for (unsigned i = 0; i < f->count; ++i) {
        struct user_surface_rect r = f->rects[i];
        uint32_t end = ((r.y + r.height - 1) * width + r.x + r.width) * 4;
        if (f->pixels > (user_ptr)-1 - (end - 1)) return USER_EFAULT;
        for (unsigned y = r.y; y < r.y + r.height; ++y)
            if (!vm_accessible(space, f->pixels + (y * width + r.x) * 4, r.width * 4, VM_READ))
                return USER_EFAULT;
    }
    if (fresh) {
        vm_surface_hold(surface, true);
        drop_surface(p);
        p->surface = surface;
        p->pixels = (uint32_t *)base;
    }
    if (scrolling && !s->dx && !s->rect.x && !s->rect.y && s->rect.width == width &&
        s->rect.height == p->height) {
        /* The whole surface by rows: they begin dy rows sooner. */
        unsigned up = s->dy < 0 ? (unsigned)-s->dy : p->height - (unsigned)s->dy;
        p->start = gfx_ring_row(up, p->start, p->height);
    } else if (scrolling) {
        /* Row by row, in the order that reads each row before it is
         * written: rows of a vertical scroll never overlap, so they copy. */
        struct user_surface_rect src, dst;
        pixel_scroll_boxes(s, &src, &dst);
        for (unsigned i = 0; i < dst.height; ++i) {
            unsigned row = s->dy > 0 ? dst.height - 1 - i : i;
            uint32_t *out = page_row(p, dst.y + row) + dst.x;
            const uint32_t *in = page_row(p, src.y + row) + src.x;
            if (s->dy) memcpy(out, in, dst.width * sizeof(*out));
            else memmove(out, in, dst.width * sizeof(*out));
        }
    }
    for (unsigned i = 0; i < f->count; ++i) {
        struct user_surface_rect r = f->rects[i];
        for (unsigned y = r.y; y < r.y + r.height; ++y)
            if (!vm_copy_from_user(space, page_row(p, y) + r.x, f->pixels + (y * width + r.x) * 4,
                                   r.width * 4))
                return USER_EFAULT;
    }
    p->ready = true;
    /* The page the composition shows: page_host_render takes its damage. */
    if (preview || slot != selected || panel) return (int32_t)p->start;
    presented_us = time_us();
    if (scrolling) {
        presented(slot, s);
        page_damage(s->rect);
    }
    for (unsigned i = 0; i < f->count; ++i) page_damage(f->rects[i]);
    if (f->count) presented(slot, 0);
    return (int32_t)p->start;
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
    if (notice_until && !notice_error && notice_slot == slot) {
        notice_until = 0;
        notice_pending = false;
    }
    forget_touches((int)slot);
    struct page *p = *link;
    *link = p->next;
    view_closed(slot);
    forget_keys(slot);
    if (pointer_owner == (int)slot) pointer_owner = -1;
    if (selected == slot) {
        selected = UINT32_MAX;
        /* A background exit must leave the desktop or settings in place. */
        if (!panel) browser_panel(true);
    }
    drop_surface(p);
    vm_cpu_free(p, page_pages());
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
    drop_surface(oldest);
    dirty = true;
}

bool page_host_opened(unsigned slot, const struct app *app) {
    struct page *p = page(slot);
    if (!p) {
        /* Its pixels, in the process's surface block, are CPU-only, as is
         * this. Display drivers copy their own immutable DMA snapshots
         * before submitting work. */
        p = vm_cpu_alloc(page_pages());
        if (!p) return false;
        p->slot = slot;
        /* Keep the opening order even when the kernel reuses a slot. */
        struct page **link = &pages;
        unsigned last_shell = 0;
        while (*link) {
            if ((*link)->shell_number) last_shell = (*link)->shell_number;
            link = &(*link)->next;
        }
        p->shell_number = app && app == apps_shell() ? last_shell + 1 : 0;
        p->next = 0;
        *link = p;
    }
    view_closed(slot); /* A new process lifetime must not reuse old pixels. */
    drop_surface(p);
    forget_touches((int)slot);
    p->app = app;
    page_host_surface_size(&p->width, &p->height);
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
    show_error(!app                 ? "CANNOT START PAGE / CHECK MEMORY"
               : app == apps_shell() ? "CANNOT START SHELL / CHECK MEMORY"
               : app->system         ? "CANNOT START UPDATE / CHECK MEMORY"
                                     : "CANNOT START APP / CHECK MEMORY");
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

void page_host_remote_changed(void) {
    if (panel == PANEL_REMOTE) dirty = true;
}

void page_host_network_status(bool addressed) {
    if (panel == PANEL_WIFI || panel == PANEL_REMOTE) dirty = true;
    if (addressed && boot_url[0] && !boot_url_opened) boot_url_due = true;
}

void page_host_device_status(bool entropy, bool storage, bool session) {
    (void)entropy;
    if (!storage && !session) show_error("PERSISTENT STORAGE UNAVAILABLE");
}

void page_host_clock_status(void) {
    status_next = 0;
    status_tick();
}

static void device_status(unsigned device, const char *prefix, const char *error) {
    char text[sizeof(device_message[0])] = {0};
    if (error && error[0]) {
        unsigned n = 0;
        for (; prefix[n] && n < sizeof(text) - 1; ++n) text[n] = prefix[n];
        for (const char *e = error; *e && n < sizeof(text) - 1; ++e) text[n++] = *e;
    }
    if (strcmp(text, device_message[device])) {
        memcpy(device_message[device], text, sizeof(text));
        if (device_message[device][0]) show_error(device_message[device]);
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
    if (!ready) {
        const char *prefix =
            error && error[0] ? "SECURE RANDOMNESS UNAVAILABLE: " : "SECURE RANDOMNESS UNAVAILABLE";
        unsigned n = 0;
        for (; prefix[n] && n < sizeof(text) - 1; ++n) text[n] = prefix[n];
        if (error)
            for (const char *e = error; *e && n < sizeof(text) - 1; ++e) text[n++] = *e;
    }
    if (entropy_ready != ready || strcmp(text, entropy_message)) {
        entropy_ready = ready;
        memcpy(entropy_message, text, sizeof(text));
        if (!ready) show_error(entropy_message);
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
        if (panel == PANEL_DESKTOP) dirty = true;
        else if (!panel && slot == selected) title_damage();
    }
    return 0;
}

/* The system clipboard occupies whole pages of its own. */
static unsigned clipboard_pages(size_t length) {
    return (unsigned)((length + PAGE_SIZE - 1) / PAGE_SIZE);
}

unsigned page_host_held_pages(void) {
    return clipboard ? clipboard_pages(clipboard_length) : 0;
}

static void wipe_bytes(void *memory, size_t length) {
    volatile unsigned char *p = memory;
    while (length--) *p++ = 0;
}

int32_t page_host_clipboard_write(unsigned slot, const struct vm_space *space, user_ptr text,
                                  size_t length) {
    if (!page_host_on_screen(slot)) return USER_EBUSY;
    if (length > USER_CLIPBOARD_MAX) return USER_EINVAL;
    char *copy = 0;
    if (length) {
        if (!(copy = vm_cpu_alloc(clipboard_pages(length)))) return USER_ENOMEM;
        if (!vm_copy_from_user(space, copy, text, length)) {
            wipe_bytes(copy, length);
            vm_cpu_free(copy, clipboard_pages(length));
            return USER_EFAULT;
        }
    }
    if (clipboard) {
        wipe_bytes(clipboard, clipboard_length);
        vm_cpu_free(clipboard, clipboard_pages(clipboard_length));
    }
    clipboard = copy;
    clipboard_length = length;
    if (keyboard.paste_available != (length != 0)) {
        keyboard.paste_available = length != 0;
        if (keyboard.visible) damage_key(SCREEN_PASTE_ID);
    }
    return 0;
}

int32_t page_host_clipboard_read(unsigned slot, const struct vm_space *space, user_ptr buffer,
                                 size_t size) {
    if (!page_host_on_screen(slot)) return USER_EBUSY;
    size_t count = size < clipboard_length ? size : clipboard_length;
    if (count && !vm_copy_to_user(space, buffer, clipboard, count)) return USER_EFAULT;
    return (int32_t)clipboard_length;
}

const char *page_host_paste_field(char *text, unsigned capacity, unsigned *length,
                                 unsigned *cursor, bool *all) {
    unsigned retained = *all ? 0 : *length;
    unsigned n = 0;
    while (n < clipboard_length && clipboard[n] != '\r' && clipboard[n] != '\n') {
        if (n + retained + 1 >= capacity) return "Pasted text is too long";
        if ((unsigned char)clipboard[n] < 32 || (unsigned char)clipboard[n] > 126)
            return "Paste requires printable ASCII";
        ++n;
    }
    if (!n) return 0;
    if (*all) {
        memset(text, 0, capacity);
        *cursor = 0;
        *all = false;
    }
    memmove(text + *cursor + n, text + *cursor, retained - *cursor + 1);
    memcpy(text + *cursor, clipboard, n);
    *cursor += n;
    *length = retained + n;
    return 0;
}

static void show_notice(const char *text, size_t length, unsigned slot, bool error) {
    if (!text || !length) return;
    if (length > USER_BROWSER_TITLE_MAX) length = USER_BROWSER_TITLE_MAX;
    memcpy(notice, text, length);
    notice[length] = 0;
    blank_controls(notice);
    notice_slot = slot;
    notice_error = error;
    if (frame_presented) {
        notice_pending = false;
        notice_until = time_us() + NOTICE_SHOWN_US;
        notice_damage();
    } else {
        notice_pending = true;
        notice_until = 1;
        dirty = true;
    }
}

static void show_error(const char *text) {
    if (text && text[0]) show_notice(text, strlen(text), UINT32_MAX, true);
}

int32_t page_host_browser_notice(unsigned slot, const char *text, size_t length) {
    if (!display || !page(slot)) return USER_ENODEV;
    if (!length || length > USER_BROWSER_TITLE_MAX) return USER_EINVAL;
    if (notice_until && (notice_error || (notice_slot != slot && slot != selected)))
        return USER_EBUSY;
    show_notice(text, length, slot, false);
    return 0;
}

static void browser_panel(bool open) {
    desktop_wifi_close();
    panel = (open || !page(selected)) ? PANEL_DESKTOP : PANEL_HIDDEN;
    list_dragging = false;
    address_edit = false;
    panel_press = toolbar_press = -1;
    if (notice_error) {
        notice_until = 0;
        notice_pending = false;
    }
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

/* Each + starts another local Shell. Apps and Update have one instance. */
static void open_app(const struct app *app) {
    if (app != apps_shell()) {
        for (struct page *p = pages; p; p = p->next)
            if (p->app == app) {
                page_host_select(p->slot);
                return;
            }
    }
    int32_t slot = process_app_open(app);
    if (slot < 0) {
        bool memory = slot == USER_ENOMEM;
        if (app == apps_shell())
            show_error(memory ? "NOT ENOUGH MEMORY TO OPEN SHELL" : "SHELL UNAVAILABLE");
        else if (app->system)
            show_error(memory ? "NOT ENOUGH MEMORY TO OPEN UPDATE" : "UPDATE UNAVAILABLE");
        else show_error(memory ? "NOT ENOUGH MEMORY TO OPEN APP" : "APP UNAVAILABLE");
        return;
    }
    page_host_select((unsigned)slot);
}

static void launch_app(unsigned index) {
    const struct app *app = dock_app(index);
    if (app && app->runnable) open_app(app);
}

static void browser_action(unsigned action) {
    if (action == ACTION_NOTICE) {
        notice_until = 0;
        notice_pending = false;
        if (notice_error || !page_host_select(notice_slot)) notice_damage();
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
    if (action >= ACTION_NEXT) {
        turn_page(action - ACTION_NEXT, 1);
        return;
    }
    if (action >= ACTION_PREVIOUS) {
        turn_page(action - ACTION_PREVIOUS, -1);
        return;
    }
    if (action == ACTION_UPDATE || action == ACTION_SHELL) {
        const struct app *program = action == ACTION_SHELL ? apps_shell() : apps_update();
        if (program) open_app(program);
        else show_error(action == ACTION_SHELL ? "SHELL UNAVAILABLE" : "UPDATE UNAVAILABLE");
        return;
    }
    if (action == ACTION_TOGGLE_REMOTE) {
        desktop_remote_toggle();
        return;
    }
    if (action == ACTION_WIFI || action == ACTION_REMOTE) {
        soft_cancel();
        address_edit = false;
        panel = action == ACTION_WIFI ? PANEL_WIFI : PANEL_REMOTE;
        if (panel == PANEL_WIFI) desktop_wifi_open();
        panel_press = -1;
        list_dragging = false;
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
        show_error("ENTER A VALID WEB ADDRESS");
        return;
    }
    open_url(target);
}

/* A new page for url, shown: its slot, or an error shown as a notice. */
static int32_t open_url(const char *url) {
    int32_t slot = process_web_open();
    if (slot < 0) {
        show_error(slot == USER_ENODEV ? "BROWSER SERVICES UNAVAILABLE"
                                       : "NOT ENOUGH MEMORY TO OPEN PAGE");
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
    if (screen_keyboard_paste(event)) {
        const char *error = page_host_paste_field(address, sizeof(address), &address_length,
                                                  &address_cursor, &address_all);
        if (error) show_error(error);
        else if (notice_until && notice_error) {
            notice_until = 0;
            notice_pending = false;
            notice_damage();
        }
        address_damage = true;
        return;
    }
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
        if (notice_until && notice_error) {
            notice_until = 0;
            notice_pending = false;
            notice_damage();
        }
    }
}

/* The field stays light, as the rest of the desktop's light text is, edited
 * or not: a selection is a pale highlight behind the text, never behind an
 * empty field, and the dark text stays dark on it. */
void page_host_text_field(struct framebuffer *screen, unsigned x, unsigned y, unsigned width,
                          const char *text, bool selected, int cursor) {
    int left = (int)x + DESKTOP_INSET, top = (int)y + (CONTROL_HEIGHT - DESKTOP_TEXT_HEIGHT) / 2;
    int mark = (int)y + DESKTOP_GAP, height = CONTROL_HEIGHT - 2 * DESKTOP_GAP;
    int shown = gfx_text_width(text, DESKTOP_SCALE);
    gfx_rect(screen, (int)x, (int)y, (int)width, CONTROL_HEIGHT, DESKTOP_TEXT);
    if (selected && shown) gfx_rect(screen, left - 2, mark, shown + 4, height, 0xb7eddf);
    gfx_text(screen, left, top, text, DESKTOP_SCALE, DESKTOP_BACKGROUND);
    if ((!selected || !shown) && cursor >= 0)
        gfx_rect(screen, left + cursor * DESKTOP_ADVANCE, mark, 2, height, DESKTOP_BACKGROUND);
}

/* The address, scrolled to keep the cursor in view; selected and with a
 * cursor only while edited. */
static void address_render(struct framebuffer *screen) {
    unsigned shown = address_chars();
    if (address_cursor < address_offset) address_offset = address_cursor;
    if (address_cursor > address_offset + shown - 1) address_offset = address_cursor - (shown - 1);
    char line[USER_SURFACE_WIDTH_MAX / DESKTOP_ADVANCE + 1];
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
    gfx_text_within(screen, x + DESKTOP_INSET, y + PAGE_CARD_TITLE, title, DESKTOP_SCALE,
                    dim ? DESKTOP_MUTED : DESKTOP_TEXT, room);
    gfx_text_within(screen, x + DESKTOP_INSET, y + PAGE_CARD_DETAIL, detail, 1, DESKTOP_MUTED, room);
}

static void page_list_render(struct framebuffer *screen) {
    struct pager grid = pager(WEB_LIST);
    page_host_arrows(screen, LIST_TOP, LIST_HEIGHT, grid.back, grid.next);
    unsigned index = 0, shown = 0;
    for (struct page *p = pages; p && shown < grid.count; p = p->next) {
        if (p->app || index++ < grid.first) continue;
        const char *label = p->browser.title[0] ? p->browser.title : p->browser.url;
        struct page_column card = page_host_card_column(shown % PAGE_CARD_COLUMNS);
        page_host_card(screen, card.x, LIST_TOP + shown / PAGE_CARD_COLUMNS * CARD_PITCH, card.width,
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

static void dock_tile(struct framebuffer *s, unsigned tile, unsigned y,
                      const char *glyph, unsigned scale, const char *name, uint32_t color,
                      bool enabled, bool active, const uint32_t *pixels) {
    struct page_column cell = dock_column(tile);
    unsigned x = cell.x, width = cell.width, icon_y = y + DESKTOP_GAP;
    unsigned label_y = icon_y + APP_ICON_SIZE + DESKTOP_GAP;
    uint32_t ink = enabled ? DESKTOP_TEXT : DESKTOP_MUTED;
    gfx_rect(s, x, y, width, DOCK_HEIGHT, enabled ? DESKTOP_BUTTON : DESKTOP_DISABLED);
    unsigned icon_x = x + (width - APP_ICON_SIZE) / 2;
    if (pixels) gfx_image(s, icon_x, icon_y, APP_ICON_SIZE, APP_ICON_SIZE, pixels);
    else {
        gfx_rect(s, icon_x, icon_y, APP_ICON_SIZE, APP_ICON_SIZE, color);
        desktop_label(s, x, icon_y, width, APP_ICON_SIZE, glyph, scale, ink);
    }
    unsigned label = gfx_text_width(name, 1);
    if (label <= width) gfx_text(s, x + (width - label) / 2, label_y, name, 1, ink);
    else gfx_text_within(s, x + (width % 6 + 1) / 2, label_y, name, 1, ink, width);
    if (active)
        gfx_rect(s, x + (width - 24) / 2, y + DOCK_HEIGHT - DESKTOP_GAP - 3, 24, 3, DESKTOP_ACCENT);
}

static void launcher_render(struct framebuffer *screen) {
    gfx_rect(screen, 0, BAND_TOP, (int)screen_width, SCREEN_HEIGHT - BAND_TOP, DESKTOP_BAND);
    struct pager shells = pager(SHELL_DOCK), apps = pager(APP_DOCK);
    page_host_arrows(screen, APP_Y, DOCK_HEIGHT, apps.back, apps.next);
    page_host_arrows(screen, SHELL_Y, DOCK_HEIGHT, shells.back, shells.next);
    unsigned index = 0, shown = 0;
    for (const struct page *p = pages; p && shown < shells.count; p = p->next) {
        if (!p->shell_number || index++ < shells.first) continue;
        char label[20];
        decimal(stpcpy(label, "Shell "), p->shell_number);
        dock_tile(screen, shown++, SHELL_Y, ">_", 4, label,
                  DESKTOP_BACKGROUND, true, true, 0);
    }
    dock_tile(screen, shells.count, SHELL_Y, "+", 6, "Shell", 0x17695f, true, false, 0);

    static const uint32_t colors[] = {0x285f78, 0x17695f, 0x73548c, 0x885238, 0x355996};
    const struct app *app = app_at(apps.first);
    for (unsigned i = 0; app && i < apps.count; ++i, app = app->next) {
        unsigned hue = 0;
        for (const char *p = app->id; *p; ++p) hue = hue * 31 + *p;
        uint32_t color = app->runnable ? colors[hue % (sizeof(colors) / sizeof(*colors))] : 0x36464d;
        char glyph[] = {app->icon, 0};
        dock_tile(screen, i, APP_Y, glyph, 6, app->name,
                  color, app->runnable, running(app), app->pixels);
    }
}

static void header_button(struct framebuffer *screen, unsigned x, const char *text) {
    page_host_button(screen, x, HEADER_Y, BUTTON_WIDTH, text, false);
}

/* The header's right end: stacked CPU/RAM percentages and stacked UTC date
 * and time on shared scale-1 baselines, followed by the battery (44x22,
 * replaced by the volume bar while volume changes). */
enum {
    TITLE_Y = (SURFACE_TOP - DESKTOP_TEXT_HEIGHT) / 2,
    STACK_H = 2 * DESKTOP_SMALL_HEIGHT + DESKTOP_GAP,
    STACK_TOP = (SURFACE_TOP - STACK_H) / 2,
    STACK_BOTTOM = STACK_TOP + DESKTOP_SMALL_HEIGHT + DESKTOP_GAP,
    STATS_W = 8 * 6 - 1, /* "CPU 100%" / "RAM 100%" */
    STATS_VALUE_X = 4 * 6,
    CLOCK_X = STATS_W + DESKTOP_GAP,
    CLOCK_W = 10 * 6 - 1, /* "YYYY-MM-DD" / "HH:MM UTC" */
    BATTERY_W = 44,
    BATTERY_H = 22,
    BATTERY_X = CLOCK_X + CLOCK_W + DESKTOP_SPACE,
    BATTERY_Y = (SURFACE_TOP - BATTERY_H) / 2,
    BATTERY_TIP = 3,
    VOLUME_W = BATTERY_W + BATTERY_TIP,
    VOLUME_H = DESKTOP_TEXT_HEIGHT,
    VOLUME_Y = (SURFACE_TOP - VOLUME_H) / 2,
    STATUS_WIDTH = BATTERY_X + VOLUME_W + DESKTOP_MARGIN
};

static unsigned status_left(void) { return screen_width - STATUS_WIDTH; }

/* The top bar's place between the buttons and the status block: a transient
 * notice while it lasts (green for a page, red for an error); else over a
 * page its title, else its address, or the app's name. */
static unsigned title_left(void) {
    if (panel == PANEL_DESKTOP) {
        struct desktop_header bar = desktop_header();
        return bar.update + bar.width + DESKTOP_SPACE;
    }
    return HOME_X + BUTTON_WIDTH + DESKTOP_SPACE;
}

static unsigned title_right(void) { return status_left() - DESKTOP_SPACE; }

static void title_render(struct framebuffer *screen, unsigned x, unsigned y) {
    (void)x;
    (void)y;
    unsigned left = notice_until ? notice_left() : title_left(), right = title_right();
    struct page *p = page(selected);
    if (right <= left) return;
    gfx_rect(screen, (int)left, 0, (int)(right - left), SURFACE_TOP, DESKTOP_BACKGROUND);
    if (notice_until) {
        unsigned scale = panel == PANEL_DESKTOP ||
                                 (unsigned)gfx_text_width(notice, DESKTOP_SCALE) > right - left
                             ? 1
                             : DESKTOP_SCALE;
        gfx_text_within(screen, left, (SURFACE_TOP - DESKTOP_SMALL_HEIGHT * scale) / 2, notice,
                        scale, notice_error ? DESKTOP_WARNING : DESKTOP_ACCENT, right - left);
    } else if (!panel && p) {
        const char *text = p->app                ? p->app->name
                           : p->browser.title[0] ? p->browser.title
                                                 : p->browser.url;
        char label[20];
        if (p->shell_number) {
            decimal(stpcpy(label, "Shell "), p->shell_number);
            text = label;
        }
        gfx_text_within(screen, left, TITLE_Y, text, DESKTOP_SCALE, DESKTOP_MUTED, right - left);
    }
}

static void title_damage(void) {
    if (title_right() > title_left())
        page_host_redraw_region(title_left(), 0, title_right() - title_left(), SURFACE_TOP,
                                title_render);
}

static void notice_damage(void) {
    if (panel == PANEL_DESKTOP)
        page_host_redraw_region(0, 0, status_left(), SURFACE_TOP, page_header_render);
    else title_damage();
}

static void page_header_render(struct framebuffer *screen, unsigned x, unsigned y) {
    (void)x;
    (void)y;
    gfx_rect(screen, 0, 0, (int)status_left(), SURFACE_TOP, DESKTOP_BACKGROUND);
    if (panel == PANEL_DESKTOP) {
        if (!notice_overlays_header()) {
            struct desktop_header bar = desktop_header();
            if (bar.wifi > DESKTOP_MARGIN) {
                unsigned room = bar.wifi - DESKTOP_GAP - DESKTOP_MARGIN;
                desktop_label(screen, DESKTOP_MARGIN, 0, room, SURFACE_TOP, "SOS2", DESKTOP_SCALE,
                              DESKTOP_TEXT);
            }
            page_host_button(screen, bar.wifi, HEADER_Y, bar.width, "WI-FI", false);
            page_host_button(screen, bar.remote, HEADER_Y, bar.width, "REMOTE", false);
            page_host_button(screen, bar.update, HEADER_Y, bar.width, "UPDATE",
                             running(apps_update()));
        }
    } else {
        if (!panel) header_button(screen, CLOSE_X, "CLOSE");
        else desktop_label(screen, CLOSE_X, 0, BUTTON_WIDTH, SURFACE_TOP, "SOS2", DESKTOP_SCALE,
                           DESKTOP_TEXT);
        header_button(screen, HOME_X, "HOME");
    }
    title_render(screen, 0, 0);
}

static void format_percent(char out[5], unsigned value) {
    if (value > 100) value = 100;
    char *p = decimal(out, value);
    *p++ = '%';
    *p = 0;
}

static void stats_render(struct framebuffer *screen) {
    int left = (int)status_left();
    char digits[5];
    format_percent(digits, status_cpu);
    gfx_text(screen, left, STACK_TOP, "CPU", 1, DESKTOP_MUTED);
    gfx_text(screen, left + STATS_VALUE_X, STACK_TOP, digits, 1,
             status_cpu >= 90 ? DESKTOP_WARNING : DESKTOP_TEXT);
    format_percent(digits, status_ram);
    gfx_text(screen, left, STACK_BOTTOM, "RAM", 1, DESKTOP_MUTED);
    gfx_text(screen, left + STATS_VALUE_X, STACK_BOTTOM, digits, 1,
             status_ram_low || status_ram >= 90 ? DESKTOP_WARNING : DESKTOP_TEXT);
}

/* UTC calendar date from Unix days (1970-01-01 = 0), civil_from_days. */
static void utc_date(uint64_t days, unsigned *year, unsigned *month, unsigned *day) {
    uint64_t z = days + 719468;
    uint64_t era = z / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    uint64_t y = (uint64_t)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    *day = doy - (153 * mp + 2) / 5 + 1;
    *month = mp < 10 ? mp + 3 : mp - 9;
    *year = (unsigned)(y + (*month <= 2));
}

static void clock_render(struct framebuffer *screen) {
    int left = (int)(status_left() + CLOCK_X);
    char date[11] = "---- -- --";
    char time[6] = "--:--";
    if (status_minute != UINT64_MAX) {
        unsigned year, month, day;
        utc_date(status_minute / 1440, &year, &month, &day);
        date[0] = (char)('0' + year / 1000 % 10);
        date[1] = (char)('0' + year / 100 % 10);
        date[2] = (char)('0' + year / 10 % 10);
        date[3] = (char)('0' + year % 10);
        date[4] = '-';
        date[5] = (char)('0' + month / 10);
        date[6] = (char)('0' + month % 10);
        date[7] = '-';
        date[8] = (char)('0' + day / 10);
        date[9] = (char)('0' + day % 10);
        unsigned hour = (unsigned)(status_minute / 60 % 24),
                 minute = (unsigned)(status_minute % 60);
        time[0] = (char)('0' + hour / 10);
        time[1] = (char)('0' + hour % 10);
        time[3] = (char)('0' + minute / 10);
        time[4] = (char)('0' + minute % 10);
    }
    gfx_text(screen, left, STACK_TOP, date, 1, DESKTOP_MUTED);
    gfx_text(screen, left, STACK_BOTTOM, time, 1, DESKTOP_TEXT);
    gfx_text(screen, left + 6 * 6, STACK_BOTTOM, "UTC", 1, DESKTOP_MUTED);
}

/* A bar, filled to the level, in the battery's place: white for the
 * speakers, green for headphones. */
static void volume_render(struct framebuffer *screen) {
    unsigned color = volume_headphones ? DESKTOP_ACCENT : DESKTOP_TEXT;
    int x = (int)(status_left() + BATTERY_X);
    gfx_rect(screen, x, VOLUME_Y, VOLUME_W, VOLUME_H, color);
    gfx_rect(screen, x + 2, VOLUME_Y + 2, VOLUME_W - 4, VOLUME_H - 4, DESKTOP_BACKGROUND);
    if (volume_level)
        gfx_rect(screen, x + 3, VOLUME_Y + 3, (VOLUME_W - 6) * volume_level / volume_steps,
                 VOLUME_H - 6, color);
}

/* The outline is green on a charger and red at 15 % or less. While the
 * battery charges, a plus on its level bar; otherwise the percentage, in
 * white at the buttons' size over the level bar in a darker shade of the
 * outline, so the digits read on the bar and beside it alike. Without a
 * gauge, an empty outline. */
static void battery_render(struct framebuffer *screen) {
    const struct battery_view *b = &status_battery;
    bool low = b->percent <= 15;
    unsigned color = !b->available ? DESKTOP_MUTED : b->charger ? DESKTOP_ACCENT
                     : low ? DESKTOP_WARNING : DESKTOP_TEXT;
    const int left = (int)(status_left() + BATTERY_X);
    gfx_rect(screen, left, BATTERY_Y, BATTERY_W, BATTERY_H, color);
    gfx_rect(screen, left + 2, BATTERY_Y + 2, BATTERY_W - 4, BATTERY_H - 4, DESKTOP_BACKGROUND);
    gfx_rect(screen, left + BATTERY_W, BATTERY_Y + 7, BATTERY_TIP, BATTERY_H - 14, color);
    if (!b->available) return;
    int bar = (int)((BATTERY_W - 6) * b->percent / 100);
    if (b->charging) {
        gfx_rect(screen, left + 3, BATTERY_Y + 3, bar, BATTERY_H - 6, color);
        int x = left + BATTERY_W / 2, y = BATTERY_Y + BATTERY_H / 2;
        gfx_rect(screen, x - 2, y - 6, 4, 12, DESKTOP_BACKGROUND);
        gfx_rect(screen, x - 6, y - 2, 12, 4, DESKTOP_BACKGROUND);
        gfx_rect(screen, x - 1, y - 5, 2, 10, color);
        gfx_rect(screen, x - 5, y - 1, 10, 2, color);
        return;
    }
    gfx_rect(screen, left + 3, BATTERY_Y + 3, bar, BATTERY_H - 6,
             b->charger ? 0x1f5c4e
             : low      ? 0x73302a
                        : DESKTOP_BUTTON);
    char digits[12];
    *decimal(digits, b->percent) = 0;
    desktop_label(screen, left, BATTERY_Y, BATTERY_W, BATTERY_H, digits, DESKTOP_SCALE, DESKTOP_TEXT);
}

static void status_render(struct framebuffer *screen, unsigned x, unsigned y) {
    (void)x;
    (void)y;
    gfx_rect(screen, (int)status_left(), 0, STATUS_WIDTH, SURFACE_TOP, DESKTOP_BACKGROUND);
    stats_render(screen);
    clock_render(screen);
    if (volume_until) volume_render(screen);
    else battery_render(screen);
}

static void status_tick(void) {
    uint64_t now = loop_time_us();
    if (volume_until && now >= volume_until) {
        volume_until = 0;
        page_host_redraw_region(status_left(), 0, STATUS_WIDTH, SURFACE_TOP, status_render);
    }
    if (notice_pending && frame_presented) {
        notice_pending = false;
        notice_until = now + NOTICE_SHOWN_US;
    } else if (!notice_pending && notice_until && now >= notice_until) {
        notice_until = 0;
        notice_damage();
    }
    if (now < status_next) return;
    status_next = now + STATUS_PERIOD_US;
    uint64_t us = 0, minute = system_clock_read(&us) ? us / 60000000 : UINT64_MAX;
    struct battery_view battery = *battery_view();
    if (battery.percent > 100) battery.available = false;
    unsigned cpu = status_cpu, ram = status_ram;
    bool ram_low = status_ram_low;
    if (!monitor_ready || now >= monitor_next) {
        uint64_t user_us = process_cpu_us();
        if (!monitor_ready) {
            monitor_ready = true;
            monitor_at = now;
            monitor_user_us = user_us;
            cpu = 0;
        } else if (now > monitor_at) {
            uint64_t wall = now - monitor_at;
            uint64_t busy = user_us >= monitor_user_us ? user_us - monitor_user_us : 0;
            unsigned cpus = process_cpu_count();
            if (!cpus) cpus = 1;
            uint64_t capacity = wall <= UINT64_MAX / cpus ? wall * cpus : UINT64_MAX;
            if (busy >= capacity) cpu = 100;
            else if (capacity <= UINT64_MAX / 101)
                cpu = (unsigned)((busy * 100 + capacity / 2) / capacity);
            else cpu = (unsigned)(busy / (capacity / 100));
            if (cpu > 100) cpu = 100;
            monitor_at = now;
            monitor_user_us = user_us;
        }
        unsigned total = pages_total(), avail = pages_available();
        unsigned used = avail < total ? total - avail : 0;
        ram = total ? (unsigned)(((uint64_t)used * 100 + total / 2) / total) : 0;
        if (ram > 100) ram = 100;
        ram_low = total && avail < PAGES_SHORT;
        monitor_next = now + MONITOR_PERIOD_US;
    }
    if (minute != status_minute || battery.available != status_battery.available ||
        battery.percent != status_battery.percent || battery.charger != status_battery.charger ||
        battery.charging != status_battery.charging || cpu != status_cpu || ram != status_ram ||
        ram_low != status_ram_low) {
        status_minute = minute;
        status_battery = battery;
        status_cpu = cpu;
        status_ram = ram;
        status_ram_low = ram_low;
        page_host_redraw_region(status_left(), 0, STATUS_WIDTH, SURFACE_TOP, status_render);
    }
}

void page_host_volume(unsigned level, unsigned steps, bool headphones) {
    volume_steps = steps ? steps : 1;
    volume_level = level > volume_steps ? volume_steps : level;
    volume_headphones = headphones;
    volume_until = time_us() + VOLUME_SHOWN_US;
    page_host_redraw_region(status_left(), 0, STATUS_WIDTH, SURFACE_TOP, status_render);
}

static void browser_render(struct framebuffer *screen) {
    if (!panel) return;
    gfx_rect(screen, 0, SURFACE_TOP, (int)screen_width, USER_SURFACE_HEIGHT, DESKTOP_BACKGROUND);
    if (panel == PANEL_WIFI) {
        desktop_wifi_render(screen);
        return;
    }
    if (panel == PANEL_REMOTE) {
        desktop_remote_render(screen);
        return;
    }
    address_render(screen);
    page_host_button(screen, open_x(), ADDRESS_Y, BUTTON_WIDTH, "OPEN", false);
    page_list_render(screen);
    launcher_render(screen);
}

/* The current pass's next band, and once it is the last, the region shown.
 * A scaled page's pass draws from its surface, which it reads as it goes, a
 * band about as long to draw as the desktop's. */
static void web_pass_step(void) {
    if (web_pass.next >= web_pass.bottom) return;
    struct page *p = pages_scaled() ? page(selected) : 0;
    if (pages_scaled() && (!p || !p->ready || panel)) {
        web_pass.next = web_pass.bottom;
        presents_take(&pass_presents);
        return;
    }
    unsigned rows = (p ? 4 * WEB_BAND_PIXELS : WEB_BAND_PIXELS) / web_pass.width;
    if (!rows) rows = 1;
    unsigned end = web_pass.bottom - web_pass.next > rows ? web_pass.next + rows : web_pass.bottom;
    struct framebuffer frame;
    if (p) {
        frame = surface_frame(p);
        (void)display_draw_page(display, &frame, p->start, web_pass.left, web_pass.next,
                                web_pass.width, end - web_pass.next);
    } else
        (void)display_draw_region(display, &composition, web_pass.left,
                                  web_pass.next + SURFACE_TOP, web_pass.width,
                                  end - web_pass.next);
    web_pass.next = end;
    if (end == web_pass.bottom) {
        bool page = presents_take(&pass_presents);
        if (p)
            display_show_page(display, &frame, web_pass.left, web_pass.top, web_pass.width,
                              web_pass.bottom - web_pass.top);
        else
            display_show_region(display, &composition, web_pass.left, web_pass.top + SURFACE_TOP,
                                web_pass.width, web_pass.bottom - web_pass.top);
        if (page) probe_handoff(pass_presented_us);
    }
}

static bool full_redraw_due(void) {
    bool holding = pressed && (panel || toolbar_press >= 0 ||
                               (keyboard.visible && keyboard.pressed >= 0));
    return dirty && !(frame_presented && holding);
}

bool page_host_frame_pending(void) {
    return display && (full_redraw_due() || address_damage || keyboard_damage || widget_count ||
                       web_damage.right || web_pass.next < web_pass.bottom);
}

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
    if (!page_host_frame_pending()) return;
    /* A phone scanout is uncached. Comparing a whole frame to highlight one
     * key can exceed the touch report deadline and turn its release into a
     * cancellation. Paint key/entry damage directly, and postpone unrelated
     * full redraws until the control gesture ends, including settings buttons
     * and fields. Web drags still paint. No touch deadline is relaxed. */
    struct page *visible_page = panel ? 0 : page(selected);
    if (!full_redraw_due()) {
        /* Damage that comes during a pass waits for the next. */
        if (web_damage.right && web_pass.next >= web_pass.bottom) {
            bool page_scaled = pages_scaled();
            unsigned height = visible_page ? shown_rows(visible_page) : 0;
            unsigned bottom = web_damage.bottom < height ? web_damage.bottom : height;
            if (visible_page && visible_page->ready && web_damage.top < bottom) {
                unsigned x = web_damage.left, width = web_damage.right - x;
                web_pass = (__typeof__(web_pass)){x, width, web_damage.top, web_damage.top,
                                                  bottom};
                if (page_scaled)
                    compose_scaled(visible_page, x, web_damage.top, width,
                                   bottom - web_damage.top);
                else {
                    compose(visible_page, x, web_damage.top, width, bottom - web_damage.top);
                    remote_desktop_damage(&composition, x, composed_top + web_damage.top, width,
                                          bottom - web_damage.top);
                }
                /* A remote viewer moves a scroll's pixels too, if all of
                 * them show (none under the keyboard). */
                if (presents.scrolled && !presents.mixed &&
                    presents.scroll.rect.y + presents.scroll.rect.height <= height)
                    remote_desktop_scroll(&presents.scroll, composed_top);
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
            (void)display_present_region(display, &composition, d->x, d->y, d->width,
                                         d->height);
        }
        widget_count = 0;
        if (address_damage && panel == PANEL_DESKTOP) {
            address_render(&composition);
            (void)display_present_region(display, &composition, DESKTOP_MARGIN, ADDRESS_Y,
                                         address_width(), CONTROL_HEIGHT);
        }
        if (keyboard.visible) {
            struct screen_key key;
            for (unsigned id = 0; id < 64 && screen_keyboard_key(&keyboard, id, &key); ++id) {
                if (!(keyboard_damage & (UINT64_C(1) << id))) continue;
                screen_keyboard_render_key(&keyboard, &composition, &key);
                (void)display_present_region(display, &composition, (unsigned)key.x,
                                             (unsigned)key.y, (unsigned)key.w, (unsigned)key.h);
            }
        }
        address_damage = false;
        keyboard_damage = 0;
        return;
    }
    struct framebuffer *physical = display;
    struct framebuffer *display = &composition;
    /* The background, but under a panel's own and a page's rows. */
    struct page *p = panel ? 0 : page(selected);
    bool shown = p && p->ready;
    unsigned page_rows = shown ? p->viewport : 0;
    gfx_rect(display, 0, 0, (int)screen_width, SURFACE_TOP, DESKTOP_BACKGROUND);
    if (!panel)
        gfx_rect(display, 0, (int)(SURFACE_TOP + page_rows), (int)screen_width,
                 (int)(USER_SURFACE_HEIGHT - page_rows), DESKTOP_BACKGROUND);
    page_header_render(display, 0, 0);
    struct page *shown_scaled = 0;
    if (!panel) {
        if (shown && pages_scaled()) {
            compose_scaled(p, 0, 0, p->width, p->height);
            shown_scaled = p;
        } else if (shown) {
            compose(p, 0, 0, p->width, page_rows);
        } else {
            desktop_label(display, 0, SURFACE_TOP, screen_width, p ? p->viewport : USER_SURFACE_HEIGHT,
                          p && p->app ? "LOADING..." : "LOADING PAGE...", DESKTOP_SCALE, DESKTOP_MUTED);
        }
    }
    status_render(display, status_left(), 0);
    browser_render(display);
    screen_keyboard_render(&keyboard, display);
    /* The pass this replaces, and the page's pixels composed whole. */
    presents_take(&pass_presents);
    bool page = presents_take(&presents);
    if (shown_scaled) {
        /* The desktop above and below the page, the page's own pixels, then
         * all of it shown at once. */
        unsigned below = SURFACE_TOP + shown_scaled->viewport;
        (void)display_draw_region(physical, display, 0, 0, screen_width, SURFACE_TOP);
        if (below < SCREEN_HEIGHT)
            (void)display_draw_region(physical, display, 0, below, screen_width,
                                      SCREEN_HEIGHT - below);
        struct framebuffer frame = surface_frame(shown_scaled);
        (void)display_draw_page(physical, &frame, shown_scaled->start, 0, 0, shown_scaled->width,
                                shown_rows(shown_scaled));
        display_show_region(physical, display, 0, 0, screen_width, SCREEN_HEIGHT);
    } else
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
