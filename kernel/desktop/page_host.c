#include "page.h"
#include "boot/arguments.h"
#include "platform.h"
#include "keyboard.h"
#include "screen_keyboard.h"
#include "process/process.h"
#include "panels.h"
#include "remote/desktop.h"
#include "boot/layout.h"
#include "display.h"
#include "apps.h"
#include "haptics.h"
#include "sos2/desktop_ui.h"

/* The desktop's columns, the screen's shape at SCREEN_HEIGHT rows
 * (display_screen_width), which it lays out in. Cached: row loops read it. */
static unsigned screen_width CPU_PRIVATE;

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

struct desktop desktop = {.panel = PANEL_DESKTOP};

const char *page_name(const struct page *p) {
    static char shell[20];
    if (!p->app) return p->browser.title[0] ? p->browser.title : p->browser.url;
    if (!p->shell_number) return p->app->name;
    decimal(stpcpy(shell, "Shell "), p->shell_number);
    return shell;
}

enum { TAP_WINDOW_US = 250000, TAP_CREDITS = 4, PASTE_WINDOW_US = 250000 };

static struct framebuffer *display;
static bool dirty = true, pressed;

static bool screen_active = true;

/* What the page on screen presented since the last pass took it. */
static struct user_surface_rect web_damage;

/* The display scales on the CPU, a page's frame a band of rows a turn:
 * scaling a video frame took the Nexus 5 1.4 ms, all of it holding CPU 0's
 * loop and every system call. A pass draws the damaged rows from the page's
 * surface, which takes no frame meanwhile (page_host_surface_present), about
 * 0.3 ms of them a turn, and shows the region once the last band is in. Rows
 * from next to bottom are left (none when they are equal). */
static struct {
    unsigned left, width, top, next, bottom;
} web_pass;

/* A band's pixels in the surface at the screen's own resolution, and scaled
 * up from the desktop's. */
enum { NATIVE_BAND = 65536, SCALED_BAND = 16384 };

/* When the page on screen last presented what the composition has yet to
 * take, and what the pass now drawing took (0: nothing). Cached, as CPU 0
 * alone reads them, every turn. */
static uint64_t presented_us CPU_PRIVATE,
    pass_presented_us CPU_PRIVATE;
/* The scroll that began it and is its only one (else no width), which a
 * remote viewer can repeat on its own copy. */
static struct user_surface_scroll presented_scroll;

/* How long a frame the shown page presents takes to reach the screen, which
 * a page's video is shown that much ahead of its sound by
 * (user_audio_status.display_us): from a present to when the display shows
 * the composition that took it, averaged. More than LATENCY_MAX_US is a
 * standby, not a frame's way, and is left out. */
enum { LATENCY_MAX_US = 250000 };

static uint32_t latency_us CPU_PRIVATE;

/* The display has just shown the pixels the page presented then. */
static void probe_handoff(uint64_t *presented) {
    int64_t sample = (int64_t)(time_us() - *presented), average = latency_us;
    if (*presented && sample <= LATENCY_MAX_US)
        latency_us = (uint32_t)(average ? average + (sample - average) / 8 : sample);
    *presented = 0;
}

uint32_t page_host_display_latency_us(void) { return latency_us; }

static struct widget_damage {
    unsigned x, y, width, height;
    void (*paint)(struct framebuffer *);
} widget_damage[8];

static unsigned widget_count;
static uint64_t keyboard_damage;

static unsigned current_modifiers;
static int toolbar_press = -1;
/* The keys and the pointer the page on screen saw go down. */
static bool held[256], pointer_held;
/* The physical screen stays on its chosen input path (raw: contacts go to the
 * page on screen) until every contact lifts. That page can be gone sooner
 * (not owned), for example when Home is pressed. */
static struct touchscreen {
    bool raw, owned, primary_down;
    uint16_t present, captured;
    struct touch_point points[USER_TOUCH_CONTACT_MAX], starts[USER_TOUCH_CONTACT_MAX];
} touch;
static struct screen_keyboard keyboard;
static char *clipboard;
static size_t clipboard_length;
static unsigned clipboard_owner = UINT32_MAX;
/* CPU-only retained composition: the desktop's screen_width by SCREEN_HEIGHT
 * at sos2.scale= (page_host_init), drawn in the desktop's coordinates
 * (struct framebuffer's columns and rows) at its own pixels. Device queues
 * take their own snapshots; no DMA engine sees this cached surface or the
 * CPU-private section directly. */
static uint32_t composition_pixels[SOS2_DESKTOP_PIXELS]
    __attribute__((aligned(4096))) CPU_PRIVATE;
_Static_assert(SOS2_DESKTOP_PIXELS >= USER_SURFACE_WIDTH_MAX * SCREEN_HEIGHT, "the widest desktop");
static struct framebuffer composition;
static unsigned default_rows;
static enum remote_size pending_size;
static bool size_enabled;
/* The composition's first row of the page area: the desktop's SURFACE_TOP. */
static unsigned composed_top;

/* sos2.open's URL, which the render opens after the first address and
 * again whenever its page closes (its process ended: a crash); an open or a
 * start that fails (no memory yet) is tried again a second later. */
static char boot_url[USER_BROWSER_URL_MAX + 1];
static uint64_t boot_url_at CPU_PRIVATE; /* 0: not due */
static unsigned boot_slot = UINT32_MAX;
static int size_press = -1; /* the Remote panel's size, or -1 */

static void damage_key(int id) {
    if (id >= 0 && id < 64) keyboard_damage |= UINT64_C(1) << id;
}

/* A point on the screen in the desktop's coordinates: on a turned panel, its
 * row is the desktop's column and its column, from the right, the desktop's
 * row (sdk/include/sos2/graphics.h). Past an edge it lies past the desktop's. */
static struct pointer_event logical_pointer(const struct pointer_event *point) {
    struct pointer_event result = *point;
    uint32_t x = point->x, y = point->y;
    if (display->turned) {
        x = point->y;
        y = point->x < display->width ? display->width - 1 - point->x : UINT32_MAX;
    }
    uint32_t width = gfx_width(display), height = gfx_height(display);
    result.x = x >= width ? screen_width : (uint32_t)((uint64_t)x * screen_width / width);
    result.y = y >= height ? SCREEN_HEIGHT : (uint32_t)((uint64_t)y * SCREEN_HEIGHT / height);
    return result;
}

static struct user_event focus_event(const struct page *p, unsigned type) {
    return p == front() ? (struct user_event){.type = type, .flags = USER_EVENT_FOCUSED,
                                              .modifiers = current_modifiers}
                        : (struct user_event){.type = type};
}

static void forget_touches(void) {
    touch.owned = false;
    touch.captured = 0;
}

/* The page on screen no longer holds what it saw go down. */
static void forget_input(void) {
    memset(held, 0, sizeof(held));
    pointer_held = false;
    forget_touches();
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
    p->head = 0;
    p->count = 1;
    p->paste_until = 0;
    if (p == front()) forget_input();
    p->events[0] = focus_event(p, USER_EVENT_RESET);
}

static void enqueue(struct page *p, struct user_event event) {
    if (merge_touch_motion(p, &event)) return;
    if (p->count == EVENT_COUNT) {
        /* Lost releases cannot leave a drag, modifier or key held. Drop stale
         * input and explicitly reset WebKit instead of synthesizing a click. */
        reset_page_input(p);
        if (p == front()) {
            keyboard.pressed = -1;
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

static void enqueue_touch(unsigned id, unsigned flags) {
    struct touch_point point = touch.points[id];
    enqueue(desktop.selected,
            (struct user_event){.type = USER_EVENT_TOUCH, .code = id, .flags = flags,
                                .modifiers = current_modifiers, .x = point.x, .y = point.y});
}

static void end_touch(unsigned id, unsigned flags) {
    touch.captured &= ~(1u << id);
    enqueue_touch(id, flags);
}

static void cancel_touches(void) {
    for (unsigned id = 0; id < USER_TOUCH_CONTACT_MAX; ++id)
        if (touch.captured & (1u << id)) end_touch(id, USER_EVENT_CANCEL);
    forget_touches();
}

static void credit_tap(struct page *p) {
    uint64_t now = time_us();
    if (now >= p->tap_until) p->taps = 0;
    if (p->taps < TAP_CREDITS) ++p->taps;
    p->tap_until = now + TAP_WINDOW_US;
}

static void update_keyboard(void);

static void soft_emit(const struct user_event *key, char text) {
    static bool to_page; /* the page on screen saw the key go down */
    bool down = key->flags & USER_EVENT_DOWN;
    if (down) to_page = false;
    if (down && desktop_wifi_editing()) {
        desktop_wifi_key(key, text);
        update_keyboard();
    } else if (down && desktop_home_editing()) {
        desktop_home_key(key, text);
        update_keyboard();
    } else if (front() && (down || to_page)) {
        /* Enter in the address field can open a page: its release is not for it. */
        to_page = down;
        struct user_event event = *key;
        if (!key_paste(key)) event.modifiers |= current_modifiers;
        enqueue(desktop.selected, event);
    }
}

static void soft_cancel(void) {
    int before = keyboard.pressed;
    screen_keyboard_cancel(&keyboard);
    if (before != keyboard.pressed) damage_key(before);
}

static void update_keyboard(void) {
    bool visible = desktop_wifi_editing() || desktop_home_editing() ||
                   (front() && desktop.selected->keyboard_wanted);
    if (visible != keyboard.visible) {
        screen_keyboard_show(&keyboard, visible);
        dirty = true;
    }
    for (struct page *p = desktop.pages; p; p = p->next) {
        /* The desktop's own editors use the keyboard over the panel; never
         * resize the hidden selected page for them. */
        unsigned height =
            visible && p == front() ? screen_keyboard_top() - SURFACE_TOP : USER_SURFACE_HEIGHT;
        if (height < p->viewport)
            for (unsigned id = 0; id < USER_TOUCH_CONTACT_MAX; ++id)
                if ((touch.captured & (1u << id)) && touch.points[id].y >= height)
                    end_touch(id, USER_EVENT_CANCEL);
        p->viewport = height;
    }
}

int32_t page_host_surface_keyboard(unsigned slot, unsigned enabled) {
    struct page *p = page(slot);
    if (enabled > 1) return USER_EINVAL;
    if (!p) return USER_ENODEV;
    p->keyboard_wanted = enabled != 0;
    update_keyboard();
    return 0;
}

int32_t page_host_surface_multitouch(unsigned slot, unsigned enabled) {
    struct page *p = page(slot);
    if (enabled > 1) return USER_EINVAL;
    if (!p) return USER_ENODEV;
    p->multitouch = enabled != 0;
    if (!enabled && p == front()) cancel_touches();
    return 0;
}

int32_t page_host_haptic_tap(unsigned slot) {
    struct page *p = page(slot);
    if (!p) return USER_ENODEV;
    if (!screen_active || !p->taps || time_us() >= p->tap_until) return USER_EAGAIN;
    --p->taps;
    haptics_tap();
    return 0;
}

static bool soft_input(const struct pointer_event *event) {
    struct screen_keyboard before = keyboard;
    bool consumed = screen_keyboard_handle(&keyboard, event, time_us());
    /* A finger landing on a key; a held Backspace repeats without one. */
    if (keyboard.pressed >= 0 && keyboard.pressed != before.pressed) haptics_tap();
    if (before.visible && !keyboard.visible) {
        desktop_home_hide_keyboard();
        desktop_wifi_hide_keyboard();
        /* Hiding a desktop field's keyboard leaves the background page alone. */
        if (front()) desktop.selected->keyboard_wanted = false;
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

static void cancel_pointer(void) {
    /* Only a gesture this page owns needs cancelling. Unowned cancels (e.g.
     * hovering the header) would fill the queue and reset click counting. */
    if (!pointer_held) return;
    pointer_held = false;
    enqueue(desktop.selected, (struct user_event){.type = USER_EVENT_POINTER,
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
 * (page_top, kernel/desktop/display.c). */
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

static void compose_at(unsigned rows) {
    unsigned columns = composed_columns(rows);
    composition = (struct framebuffer){.pixels = composition_pixels,
                                       .width = columns,
                                       .height = rows,
                                       .stride = columns * 4,
                                       .format = PIXEL_XRGB8888,
                                       .columns = screen_width,
                                       .rows = SCREEN_HEIGHT};
    composed_top = gfx_scaled_edge(SURFACE_TOP, rows, SCREEN_HEIGHT);
}

void page_host_init(struct framebuffer *screen, const char *bootargs) {
    display = screen;
    screen_width = display_screen_width(gfx_width(screen), gfx_height(screen));
    default_rows = composed_rows(display_scale(bootargs));
    compose_at(default_rows);
    remote_desktop_init(&composition);
    keyboard = (struct screen_keyboard){.width = screen_width, .emit = soft_emit, .pressed = -1};
    char text[USER_BROWSER_URL_MAX + 1];
    if (boot_argument_copy(bootargs, "sos2.open=", text, sizeof(text)) &&
        !desktop_home_url(text, boot_url))
        panic("invalid sos2.open boot argument");
}

/* Says why nothing opened: there is no program, or no memory. */
static void open_error(int32_t error, const char *name) {
    char text[48];
    if (error == USER_ENODEV) stpcpy(stpcpy(text, name), " UNAVAILABLE");
    else stpcpy(stpcpy(text, "NOT ENOUGH MEMORY TO OPEN "), name);
    desktop_bar_error(text);
}

/* Whether a web page's process started, given how that went. */
static bool web_started(int32_t result) {
    if (result < 0) open_error(result, result == USER_ENODEV ? "BROWSER SERVICES" : "PAGE");
    return result >= 0;
}

/* A page that comes on screen or leaves it learns whether it has the focus,
 * and nothing that came before. */
static void refocus(struct page *p) {
    if (!p) return;
    p->count = p->head = 0;
    p->paste_until = 0;
    enqueue(p, focus_event(p, USER_EVENT_FOCUS));
}

void page_host_show(struct page *p, enum panel next) {
    struct page *before = front();
    if (before || next == PANEL_HIDDEN) {
        soft_cancel();
        keyboard.shift = false;
        forget_input();
    }
    desktop.selected = p;
    desktop.panel = next;
    if (front() != before) presented_us = pass_presented_us = 0; /* that will not show */
    desktop_wifi_close();
    desktop_home_close();
    size_press = toolbar_press = -1;
    if (next <= PANEL_DESKTOP) desktop_bar_drop(UINT32_MAX);
    refocus(before);
    refocus(front());
    update_keyboard();
    dirty = true;
}

void page_host_home(void) { page_host_show(desktop.selected, PANEL_DESKTOP); }

bool page_host_select(struct page *p) {
    /* A parked page starts again at the address it last showed (browser.url). */
    if (!p || (p->parked && !web_started(process_web_resume(p->slot)))) return false;
    p->parked = false;
    desktop_home_turn_to(p);
    page_host_show(p, PANEL_HIDDEN);
    return true;
}

static void desktop_pointer(const struct pointer_event *event);
static void desktop_wheel(const struct pointer_event *point, int32_t dx, int32_t dy);

void page_host_input(const struct pointer_event *event) {
    struct pointer_event logical = logical_pointer(event);
    desktop_pointer(&logical);
}

static bool in_surface(const struct page *p, const struct pointer_event *point) {
    return point->x < screen_width && point->y >= SURFACE_TOP &&
           point->y < SURFACE_TOP + p->viewport;
}

static struct page *multitouch_page(void) {
    struct page *p = screen_active ? front() : 0;
    return p && p->multitouch ? p : 0;
}

bool page_host_touch_wanted(void) { return touch.raw || multitouch_page(); }

static void route_contacts(struct page *p, const struct touch_frame *frame, uint16_t previous) {
    for (unsigned id = 0; id < USER_TOUCH_CONTACT_MAX; ++id) {
        unsigned bit = 1u << id;
        if ((touch.captured & bit) && !(frame->active & bit))
            end_touch(id, frame->off_panel & bit ? USER_EVENT_CANCEL : 0);
    }
    for (unsigned id = 0; id < USER_TOUCH_CONTACT_MAX && touch.owned; ++id) {
        unsigned bit = 1u << id;
        if (!(frame->active & bit)) continue;
        bool captured = (touch.captured & bit) != 0;
        if (!captured && (previous & bit)) continue; /* Already down outside this surface. */
        struct pointer_event point = logical_pointer(&(struct pointer_event){
            .x = frame->points[id].x, .y = frame->points[id].y
        });
        if (!in_surface(p, &point)) {
            if (captured) end_touch(id, USER_EVENT_CANCEL);
            continue;
        }
        struct touch_point local = {point.x, point.y - SURFACE_TOP};
        if (captured && local.x == touch.points[id].x && local.y == touch.points[id].y) continue;
        if (!captured) touch.starts[id] = local;
        touch.points[id] = local;
        touch.captured |= bit;
        enqueue_touch(id, USER_EVENT_DOWN | (captured ? 0 : USER_EVENT_TOUCH_BEGIN));
        if (!captured && touch.owned) credit_tap(p);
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
        if (in_surface(p, &point)) touch.raw = touch.owned = true;
    }
    if (!touch.raw) {
        if (!p && frame->state == TOUCH_FRAME_NONE) touch.present = 0;
        if (primary) page_host_input(primary);
        return;
    }

    if (frame->state == TOUCH_FRAME_LOST || idle)
        cancel_touches();
    else if (report && p && touch.owned)
        route_contacts(p, frame, previous);
    if ((report || idle) && !touch.present) {
        touch.raw = false;
        forget_touches();
    }
}

void page_host_remote_pointer(const struct pointer_event *point, int32_t wheel) {
    if (!screen_active) return;
    desktop_pointer(point);
    if (wheel) desktop_wheel(point, 0, wheel);
}

void page_host_remote_key(const struct user_event *event) {
    /* A release always: the page saw the key go down. */
    if (screen_active || !(event->flags & USER_EVENT_DOWN)) page_host_keyboard(event);
}

/* The pointer at a point of the desktop. */
static void desktop_pointer(const struct pointer_event *event) {
    bool release = pressed && !event->down && !event->cancelled,
         press = !pressed && event->down && !event->cancelled;
    int toolbar = desktop_bar_hit(event->x, event->y);
    if (press) {
        toolbar_press = toolbar;
        /* Keep focus until the action fires. A drag off Close cancels it. */
        if (toolbar >= 0) haptics_tap();
    }
    pressed = event->down && !event->cancelled;
    if (soft_input(event)) {
        cancel_pointer();
        return;
    }
    if (event->cancelled) {
        desktop_wifi_pointer(event, false, false);
        desktop_home_pointer(event, false, false);
        toolbar_press = size_press = -1;
        cancel_pointer();
        return;
    }
    if (desktop.panel) {
        if (toolbar_press >= 0) { /* begun on a top-bar button: stays in the top bar */
            if (release && toolbar == toolbar_press) desktop_bar_action(toolbar);
            if (!event->down) toolbar_press = -1;
            return;
        }
        if (desktop.panel == PANEL_REMOTE) {
            int hit = desktop_remote_hit(event->x, event->y);
            if (press && size_enabled && hit) {
                size_press = hit;
                haptics_tap();
            }
            if (release && hit == size_press) pending_size = (enum remote_size)hit;
            if (!event->down || hit != size_press) size_press = -1;
            return;
        }
        if (desktop.panel == PANEL_WIFI) desktop_wifi_pointer(event, press, release);
        else desktop_home_pointer(event, press, release);
        update_keyboard();
        return;
    }
    if (!in_surface(desktop.selected, event)) {
        cancel_pointer();
        if (release && toolbar >= 0 && toolbar == toolbar_press) desktop_bar_action(toolbar);
        if (!event->down) toolbar_press = -1;
        return;
    }
    if (release) toolbar_press = -1;
    if (press) {
        pointer_held = true;
        credit_tap(desktop.selected);
    }
    /* A drag cannot migrate out of trusted controls or another page. */
    if ((event->down || release) && !pointer_held) return;
    enqueue(desktop.selected, (struct user_event){.type = USER_EVENT_POINTER,
                                                  .flags = event->down ? USER_EVENT_DOWN : 0,
                                                  .modifiers = current_modifiers,
                                                  .code = press     ? 1u
                                                          : release ? 2u
                                                                    : 0u,
                                                  .x = event->x,
                                                  .y = event->y - SURFACE_TOP});
    if (release) pointer_held = false;
}

void page_host_wheel(const struct pointer_event *point, int32_t dx, int32_t dy) {
    struct pointer_event logical = logical_pointer(point);
    desktop_wheel(&logical, dx, dy);
}

static void desktop_wheel(const struct pointer_event *point, int32_t dx, int32_t dy) {
    if (desktop.panel) {
        if (desktop.panel == PANEL_DESKTOP) desktop_home_wheel(point->y, dy);
        return;
    }
    if (point->cancelled || (!dx && !dy) || !in_surface(desktop.selected, point)) return;
    enqueue(desktop.selected, (struct user_event){.type = USER_EVENT_WHEEL,
                                                  .modifiers = current_modifiers,
                                                  .x = point->x,
                                                  .y = point->y - SURFACE_TOP,
                                                  .delta_x = dx,
                                                  .delta_y = dy});
}

void page_host_keyboard(const struct user_event *event) {
    if (event->type == USER_EVENT_RESET) {
        soft_cancel();
        forget_input();
        dirty = true;
        current_modifiers = 0;
        for (struct page *p = desktop.pages; p; p = p->next) {
            p->count = p->head = 0;
            enqueue(p, focus_event(p, USER_EVENT_RESET));
        }
        return;
    }
    if (event->type != USER_EVENT_KEY || event->code >= 256) return;
    current_modifiers = event->modifiers;
    /* Shortcuts take only a fresh press, which then belongs to no page: its
     * repeats and release go nowhere. Keys pressed before a modifier stay
     * held, so a page still sees the release of a key it saw go down. */
    bool down = event->flags & USER_EVENT_DOWN, press = down && !(event->flags & USER_EVENT_REPEAT),
         ctrl = event->modifiers & USER_KEY_CTRL;
    if (press) held[event->code] = false;
    /* QEMU has no phone Home key: a keyboard's Home page key, or Alt+Home. */
    bool alt = event->modifiers & USER_KEY_ALT;
    if (press && (event->code == 172 || (event->code == 102 && alt))) {
        page_host_home();
        return;
    }
    /* Volume Down and Up step the active output on each press and repeat. */
    if ((event->code == 114 || event->code == 115) && down) {
        desktop_bar_volume(event->code == 115 ? 1 : -1);
        return;
    }
    if (desktop.panel == PANEL_WIFI) {
        desktop_wifi_key(event, 0);
        update_keyboard();
        return;
    }
    if (desktop.panel == PANEL_REMOTE) return;
    if (press && ctrl && event->code == 38) {
        page_host_home();
        desktop_home_edit_address();
        update_keyboard();
        return;
    }
    if (press && ctrl && event->code == 17) {
        desktop_bar_action(BAR_CLOSE);
        return;
    }
    if (desktop.panel) {
        desktop_home_key(event, 0);
        update_keyboard();
        return;
    }
    if (press && ctrl && event->code == 15) {
        page_host_select(desktop.selected->next ? desktop.selected->next : desktop.pages);
        return;
    }
    if (press) held[event->code] = true;
    if (held[event->code]) enqueue(desktop.selected, *event);
    if (!down) held[event->code] = false;
}

unsigned page_host_surface_width(void) { return screen_width; }

void page_host_surface_size(uint32_t *width, uint32_t *height) {
    *width = composition.width;
    *height = composition.height - composed_top;
}

/* A page's surface as a framebuffer. */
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

/* Pages' and apps' surfaces are the composition's page area
 * (page_host_surface_size), and the screen shows them from their own pixels
 * (display_draw_page). Only for a remote viewer does the composition take a
 * copy: rows top to bottom of width columns from x on. */
static void compose(const struct page *p, unsigned x, unsigned width, unsigned top,
                    unsigned bottom) {
    if (!remote_desktop_connected()) return;
    for (unsigned y = top; y < bottom; ++y)
        memcpy(composition_pixels + (size_t)(composed_top + y) * composition.width + x,
               page_row(p, y) + x, (size_t)width * 4);
    remote_desktop_damage(&composition, x, composed_top + top, width, bottom - top);
}

/* The rows of the page's surface in view: those above the touch keyboard,
 * or none while the surface is not on screen. */
static unsigned surface_rows(const struct page *p) {
    return screen_active && p == front() ? p->viewport : 0;
}

static bool page_host_on_screen(unsigned slot) {
    const struct page *p = page(slot);
    return p && surface_rows(p);
}

static bool surface_changed(const struct page *p) {
    return p->told_rows != surface_rows(p);
}

bool page_host_screen_on(void) { return screen_active; }

void page_host_screen_active(bool active) {
    if (!active) {
        /* Boards discard input during standby, including key releases.
         * Reset the focused page even if it doesn't request raw touch. */
        current_modifiers = 0;
        struct page *p = front();
        if (p) {
            if (p->multitouch && touch.present) touch.raw = true;
            reset_page_input(p);
        }
        touch.primary_down = false;
        if (!touch.raw) touch.present = 0;
    } else if (!screen_active) desktop_bar_wake();
    screen_active = active;
    if (active) dirty = true;
    /* The loop draws nothing in standby, and waking redraws it all: a pass
     * left must not hold the page's frames back until then. */
    else web_pass.next = web_pass.bottom = 0;
}

void page_host_preview_close(struct page *p) {
    if (!p) return;
    drop_surface(p);
    vm_cpu_free(p, PAGES(sizeof(*p)));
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
        *preview = vm_cpu_alloc(PAGES(sizeof(struct page)));
        if (!*preview) return USER_ENOMEM;
        memset(*preview, 0, sizeof(**preview));
        page_host_surface_size(&(*preview)->width, &(*preview)->height);
    }
    struct page *p = preview ? *preview : page(slot);
    if (!p || !surface || frame->count > USER_SURFACE_RECT_MAX) return USER_EINVAL;
    /* A pass draws a page's own pixels a band a turn (web_pass_step): a
     * frame waits for its end, so that the screen never shows two. */
    if (p == front() && web_pass.next < web_pass.bottom) return USER_EAGAIN;
    /* A new process's first frame, all of its pixels: its block holds them
     * from now on (the one before, a crashed process's, goes). */
    bool fresh = p->surface != surface;
    uintptr_t base = 0;
    if (fresh && !vm_shared_range(surface, 0, PAGES((size_t)p->width * p->height * 4), &base))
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
    if (p != front()) return (int32_t)p->start;
    if (!presented_us) presented_scroll = *s;
    else if (scrolling) presented_scroll.rect.width = 0;
    presented_us = time_us();
    if (scrolling) pixel_rect_join(&web_damage, s->rect);
    for (unsigned i = 0; i < f->count; ++i) pixel_rect_join(&web_damage, f->rects[i]);
    return (int32_t)p->start;
}

static bool event_pending(const struct page *p) {
    return p && (p->count || surface_changed(p));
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
        /* What the surface has become is no part of the queue, which may
         * overflow: the process learns it here. */
        if (surface_changed(p)) {
            p->told_rows = surface_rows(p);
            event = (struct user_event){.type = USER_EVENT_SURFACE,
                                        .x = (int32_t)screen_width,
                                        .y = (int32_t)p->told_rows};
        } else if (p->count) {
            event = p->events[p->head];
            p->head = (p->head + 1) % EVENT_COUNT;
            --p->count;
        } else return (int32_t)done;
        if (!vm_copy_to_user(space, at, &event, sizeof(event))) break;
        if (event.type == USER_EVENT_KEY && (event.flags & USER_EVENT_DOWN) &&
            key_paste(&event))
            p->paste_until = time_us() + PASTE_WINDOW_US;
    }
    return done ? (int32_t)done : USER_EFAULT;
}

/* The page gives up its pixels, and the screen, for the desktop, if it is on
 * it. A background exit must leave the desktop or settings in place. */
static void leave(struct page *p) {
    if (p == front()) page_host_show(0, PANEL_DESKTOP);
    if (p == desktop.selected) desktop.selected = 0;
    p->ready = false;
    drop_surface(p);
    dirty = true;
}

void page_host_closed(unsigned slot) {
    struct page **link = &desktop.pages;
    while (*link && (*link)->slot != slot) link = &(*link)->next;
    if (!*link) return;
    if (slot == boot_slot) {
        boot_slot = UINT32_MAX;
        boot_url_at = loop_time_us();
    }
    if (clipboard_owner == slot) clipboard_owner = UINT32_MAX;
    desktop_bar_drop(slot);
    struct page *p = *link;
    leave(p);
    *link = p->next;
    vm_cpu_free(p, PAGES(sizeof(*p)));
}

/* The page's process is gone, with what it asked for, and its entry stays:
 * opening it starts it again (page_host_select). */
static void park(struct page *p) {
    leave(p);
    p->parked = true;
    p->keyboard_wanted = p->multitouch = false;
    p->taps = 0;
    p->told_rows = NOT_TOLD;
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
    if (desktop.selected) desktop.selected->shown = loop_time_us();
    if (pages_available() >= PAGES_SHORT || process_reclaiming()) return;
    struct page *oldest = 0, *quiet = 0;
    for (struct page *p = desktop.pages; p; p = p->next) {
        if (p->app || p->parked || p == desktop.selected || !p->browser.url[0]) continue;
        if (!oldest || p->shown < oldest->shown) oldest = p;
        if (!process_playing(p->slot) && (!quiet || p->shown < quiet->shown)) quiet = p;
    }
    if (quiet) oldest = quiet;
    if (oldest && process_web_park(oldest->slot) >= 0) park(oldest);
}

bool page_host_opened(unsigned slot, const struct app *app) {
    /* Its pixels, in the process's surface block, are CPU-only, as is this.
     * Display drivers copy their own immutable DMA snapshots before
     * submitting work. */
    struct page *p = vm_cpu_alloc(PAGES(sizeof(*p)));
    if (!p) return false;
    /* Keep the opening order even when the kernel reuses a slot. */
    struct page **link = &desktop.pages;
    unsigned last_shell = 0;
    for (; *link; link = &(*link)->next)
        if ((*link)->shell_number) last_shell = (*link)->shell_number;
    *link = p;
    p->slot = slot;
    p->app = app;
    p->shell_number = app && app == apps_shell() ? last_shell + 1 : 0;
    p->viewport = USER_SURFACE_HEIGHT;
    p->told_rows = NOT_TOLD;
    page_host_surface_size(&p->width, &p->height);
    return true;
}

bool page_host_start_failed(unsigned slot) {
    struct page *p = page(slot);
    const struct app *app = p->app;
    bool boot = slot == boot_slot, keep = !app && p->browser.url[0] && !boot;
    if (keep) park(p);
    else page_host_closed(slot);
    if (boot) boot_url_at = loop_time_us() + 1000000;
    desktop_bar_error(!app                  ? "CANNOT START PAGE / CHECK MEMORY"
                      : app == apps_shell() ? "CANNOT START SHELL / CHECK MEMORY"
                      : app->system         ? "CANNOT START UPDATE / CHECK MEMORY"
                                            : "CANNOT START APP / CHECK MEMORY");
    return keep;
}

void page_host_redraw(void) { dirty = true; }

void page_host_redraw_region(unsigned x, unsigned y, unsigned width, unsigned height,
                             void (*paint)(struct framebuffer *)) {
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

void page_host_remote_changed(void) {
    if (desktop.panel == PANEL_REMOTE) dirty = true;
}

void page_host_network_status(bool addressed) {
    if (desktop.panel == PANEL_WIFI || desktop.panel == PANEL_REMOTE) dirty = true;
    if (addressed && boot_url[0] && boot_slot == UINT32_MAX && !boot_url_at)
        boot_url_at = loop_time_us();
}

const char *page_host_initial_url(unsigned slot) {
    const struct page *p = page(slot);
    return p && !p->app && p->browser.url[0] ? p->browser.url : 0;
}

static bool has_controls(const char *text) {
    for (; *text; ++text)
        if (is_control(*text)) return true;
    return false;
}

int32_t page_host_browser_state(unsigned slot, const struct user_browser_state *state) {
    struct page *p = page(slot);
    if (!p) return USER_ENODEV;
    if (!state || !memchr(state->url, 0, sizeof(state->url)) ||
        !memchr(state->title, 0, sizeof(state->title)))
        return USER_EINVAL;
    if (has_controls(state->url)) return USER_EINVAL;
    if (memcmp(&p->browser, state, sizeof(*state))) {
        p->browser = *state;
        blank_controls(p->browser.title);
        if (desktop.panel == PANEL_DESKTOP) dirty = true;
        else if (p == front()) desktop_bar_title_changed();
    }
    return 0;
}

/* The system clipboard occupies whole pages of its own. */
unsigned page_host_held_pages(void) {
    return PAGES(clipboard_length);
}

int32_t page_host_clipboard_write(unsigned slot, const struct vm_space *space, user_ptr text,
                                  size_t length) {
    if (!page_host_on_screen(slot)) return USER_EBUSY;
    if (length > USER_CLIPBOARD_MAX) return USER_EINVAL;
    char *copy = 0;
    if (length) {
        if (!(copy = vm_cpu_alloc(PAGES(length)))) return USER_ENOMEM;
        if (!vm_copy_from_user(space, copy, text, length)) {
            wipe(copy, length);
            vm_cpu_free(copy, PAGES(length));
            return USER_EFAULT;
        }
    }
    if (clipboard) {
        wipe(clipboard, clipboard_length);
        vm_cpu_free(clipboard, PAGES(clipboard_length));
    }
    clipboard = copy;
    clipboard_length = length;
    clipboard_owner = slot;
    if (keyboard.paste_available != (length != 0)) {
        keyboard.paste_available = length != 0;
        if (keyboard.visible) damage_key(SCREEN_PASTE_ID);
    }
    return 0;
}

int32_t page_host_clipboard_read(unsigned slot, const struct vm_space *space, user_ptr buffer,
                                 size_t size) {
    const struct page *p = page(slot);
    if (!p || !page_host_on_screen(slot)) return USER_EBUSY;
    if (clipboard_owner != slot && (!p->paste_until || time_us() >= p->paste_until))
        return USER_EBUSY;
    size_t count = size < clipboard_length ? size : clipboard_length;
    if (count && !vm_copy_to_user(space, buffer, clipboard, count)) return USER_EFAULT;
    return (int32_t)clipboard_length;
}

const char *page_host_clipboard(size_t *length) {
    *length = clipboard_length;
    return clipboard;
}

void page_host_open_app(const struct app *app, const char *name) {
    struct page *open = app == apps_shell() ? 0 : page_of(app);
    int32_t slot = open ? (int32_t)open->slot : process_app_open(app);
    if (slot < 0) open_error(slot, name);
    else page_host_select(page((unsigned)slot));
}

int32_t page_host_open_url(const char *url) {
    int32_t slot = process_web_open();
    if (!web_started(slot)) return slot;
    struct page *p = page((unsigned)slot);
    strcpy(p->browser.url, url);
    page_host_select(p);
    return slot;
}

/* A link to a new window, or a script's window: only the page in view opens
 * one, so that pages out of sight can't fill the desktop. */
int32_t page_host_browser_open(unsigned slot, const char *url, size_t length) {
    struct page *p = page(slot);
    if (!p) return USER_ENODEV;
    if (!url || length < 8 || length > USER_BROWSER_URL_MAX) return USER_EINVAL;
    if (memcmp(url, "http://", 7) && memcmp(url, "https://", 8)) return USER_EINVAL;
    char target[USER_BROWSER_URL_MAX + 1];
    memcpy(target, url, length);
    target[length] = 0;
    if (memchr(target, 0, length) || has_controls(target)) return USER_EINVAL;
    if (p != front()) return USER_EBUSY;
    int32_t opened = page_host_open_url(target);
    return opened < 0 ? opened : 0;
}

static void panel_render(struct framebuffer *screen) {
    if (!desktop.panel) return;
    gfx_rect(screen, 0, SURFACE_TOP, (int)screen_width, USER_SURFACE_HEIGHT, DESKTOP_BACKGROUND);
    if (desktop.panel == PANEL_WIFI) desktop_wifi_render(screen);
    else if (desktop.panel == PANEL_REMOTE)
        desktop_remote_render(screen, default_rows, size_enabled);
    else desktop_home_render(screen);
}

/* The current pass's next band, and once it is the last, the region shown. */
static void web_pass_step(void) {
    if (web_pass.next >= web_pass.bottom) return;
    const struct page *p = front();
    if (!p || !p->ready) {
        web_pass.next = web_pass.bottom;
        return;
    }
    unsigned band = composition.height > SCREEN_HEIGHT ? NATIVE_BAND : SCALED_BAND;
    unsigned rows = band / web_pass.width;
    unsigned end = web_pass.bottom - web_pass.next > rows ? web_pass.next + rows : web_pass.bottom;
    struct framebuffer frame = surface_frame(p);
    display_draw_page(&frame, p->start, web_pass.left, web_pass.next, web_pass.width,
                      end - web_pass.next);
    web_pass.next = end;
    if (end < web_pass.bottom) return;
    display_show_page(&frame, web_pass.left, web_pass.top, web_pass.width,
                      web_pass.bottom - web_pass.top);
    probe_handoff(&pass_presented_us);
}

static bool full_redraw_due(void) {
    bool holding = pressed && (desktop.panel || toolbar_press >= 0 ||
                               (keyboard.visible && keyboard.pressed >= 0));
    return dirty && !(desktop.presented && holding);
}

bool page_host_frame_pending(void) {
    return full_redraw_due() || keyboard_damage || widget_count || web_damage.width ||
           web_pass.next < web_pass.bottom;
}

void page_host_render(void) {
    if (boot_url_at && loop_time_us() >= boot_url_at) {
        int32_t slot = page_host_open_url(boot_url);
        boot_slot = slot < 0 ? UINT32_MAX : (unsigned)slot;
        boot_url_at = slot < 0 ? loop_time_us() + 1000000 : 0;
    }
    park_for_memory();
    /* A live surface has fixed dimensions, including a parked page's
     * and a Shell test's preview. Resize only on an empty desktop, after
     * the network poll that may have delivered the button release. */
    if (desktop.panel == PANEL_REMOTE) {
        bool enabled = default_rows > SCREEN_HEIGHT && !desktop.pages && !process_active();
        if (size_enabled != enabled) {
            size_enabled = enabled;
            size_press = -1;
            dirty = true;
        }
        unsigned rows = pending_size == REMOTE_VIDEO ? SCREEN_HEIGHT : default_rows;
        if (pending_size && enabled && rows != composition.height) {
            compose_at(rows);
            remote_desktop_resize();
            dirty = true;
        }
    }
    pending_size = REMOTE_NONE;
    desktop_bar_tick();
    screen_keyboard_tick(&keyboard, loop_time_us());
    if (!page_host_frame_pending()) return;
    /* A phone scanout is uncached. Comparing a whole frame to highlight one
     * key can exceed the touch report deadline and turn its release into a
     * cancellation. Paint key/entry damage directly, and postpone unrelated
     * full redraws until the control gesture ends, including settings buttons
     * and fields. Web drags still paint. No touch deadline is relaxed. */
    struct page *p = front();
    if (!full_redraw_due()) {
        /* Damage that comes during a pass waits for the next. */
        if (web_damage.width && web_pass.next >= web_pass.bottom) {
            unsigned height = p ? shown_rows(p) : 0;
            unsigned x = web_damage.x, width = web_damage.width, top = web_damage.y;
            unsigned bottom = top + web_damage.height;
            if (bottom > height) bottom = height;
            if (p && p->ready && top < bottom) {
                web_pass = (__typeof__(web_pass)){x, width, top, top, bottom};
                compose(p, x, width, top, bottom);
                /* Only move pixels above the touch keyboard. Rows coming
                 * from behind it are part of the exposed strip. */
                struct user_surface_scroll s = presented_scroll;
                if (presented_us && s.rect.width && s.rect.y < height) {
                    if (s.rect.height > height - s.rect.y) s.rect.height = height - s.rect.y;
                    remote_desktop_scroll(&s, composed_top);
                }
                pass_presented_us = presented_us;
            }
            web_damage.width = 0;
            /* Damage the composition did not take is not shown. */
            presented_us = 0;
        }
        web_pass_step();
        for (unsigned i = 0; i < widget_count; ++i) {
            const struct widget_damage *d = &widget_damage[i];
            /* The home screen's, and it is gone: a press holds the redraw back. */
            if (d->paint == desktop_home_address_render && desktop.panel != PANEL_DESKTOP) continue;
            d->paint(&composition);
            display_present_region(&composition, d->x, d->y, d->width, d->height);
        }
        widget_count = 0;
        if (keyboard.visible) {
            struct screen_key key;
            for (unsigned id = 0; screen_keyboard_key(&keyboard, id, &key); ++id) {
                if (!(keyboard_damage & (UINT64_C(1) << id))) continue;
                screen_keyboard_render_key(&keyboard, &composition, &key);
                display_present_region(&composition, (unsigned)key.x, (unsigned)key.y,
                                       (unsigned)key.w, (unsigned)key.h);
            }
        }
        keyboard_damage = 0;
        return;
    }
    struct framebuffer *s = &composition;
    /* The background, but under a panel's own and a page's rows. */
    bool shown = p && p->ready;
    unsigned page_rows = shown ? p->viewport : 0;
    gfx_rect(s, 0, 0, (int)screen_width, SURFACE_TOP, DESKTOP_BACKGROUND);
    if (!desktop.panel)
        gfx_rect(s, 0, (int)(SURFACE_TOP + page_rows), (int)screen_width,
                 (int)(USER_SURFACE_HEIGHT - page_rows), DESKTOP_BACKGROUND);
    desktop_bar_render(s);
    if (shown) compose(p, 0, p->width, 0, shown_rows(p));
    else if (!desktop.panel)
        desktop_label(s, 0, SURFACE_TOP, screen_width, p ? p->viewport : USER_SURFACE_HEIGHT,
                      p && p->app ? "LOADING..." : "LOADING PAGE...", DESKTOP_SCALE, DESKTOP_MUTED);
    panel_render(s);
    screen_keyboard_render(&keyboard, s);
    /* The pass this replaces, and the page's pixels composed whole. */
    pass_presented_us = 0;
    if (shown) {
        /* The desktop above and below the page, the page's own pixels, then
         * all of it shown at once. */
        unsigned below = SURFACE_TOP + page_rows;
        display_draw_region(s, 0, 0, screen_width, SURFACE_TOP);
        display_draw_region(s, 0, below, screen_width, SCREEN_HEIGHT - below);
        struct framebuffer frame = surface_frame(p);
        display_draw_page(&frame, p->start, 0, 0, p->width, shown_rows(p));
        display_show_region(s, 0, 0, screen_width, SCREEN_HEIGHT);
    } else display_present_region(s, 0, 0, screen_width, SCREEN_HEIGHT);
    probe_handoff(&presented_us);
    desktop.presented = true;
    keyboard_damage = 0;
    widget_count = 0;
    dirty = false;
    web_damage.width = 0;
    web_pass.next = web_pass.bottom = 0;
}
