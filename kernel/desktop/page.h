#ifndef SOS2_PAGE_H
#define SOS2_PAGE_H
#include "page_host.h"

/* What page_host.c, which owns the pages, shares with the top bar (bar.c)
 * and the home screen (home.c). */

/* The desktop owns focus and bounded event queues as well as presentation. */
#define EVENT_COUNT 128u
struct page {
    struct page *next;
    unsigned slot, head, count, viewport;
    uint32_t width, height; /* its surface's pixels (page_host_surface_size) */
    bool ready, keyboard_wanted, multitouch;
    /* The rows in view, as the process's last surface event told it
     * (USER_EVENT_SURFACE), or NOT_TOLD before the first. Read when the
     * process reads its events (surface_changed), so no change of the
     * desktop's has to tell. */
    unsigned told_rows;
    /* USER_SURFACE_HAPTIC: presses sent here that may each still get a buzz,
     * until tap_until, 250 ms after the latest. paste_until gates
     * USER_CLIPBOARD_READ for 250 ms after a Ctrl+V / touch Paste press is
     * delivered to this page. */
    unsigned taps;
    uint64_t tap_until, paste_until;
    /* The app this slot runs (kernel/desktop/apps.h), or NULL for a web page. Apps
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
    /* The surface block of the process that last presented, which the
     * desktop holds while it may show it (kernel/memory/vm.h), or 0; its pixels,
     * width by height, which that process maps read-only. The surface's rows
     * begin at their row start and wrap (page_row), so that a scroll of the
     * whole surface moves only the start (page_host_surface_present). */
    unsigned surface;
    uint32_t *pixels;
    unsigned start;
};

enum { NOT_TOLD = 0xffffffffu };

enum panel { PANEL_HIDDEN, PANEL_DESKTOP, PANEL_WIFI, PANEL_REMOTE };

extern struct desktop {
    struct page *pages; /* in the order they opened */
    /* The page last on screen, which a panel may cover (front), or NULL. */
    struct page *selected;
    enum panel panel;
    bool presented; /* the screen has shown the desktop */
} desktop;

static inline struct page *page(unsigned slot) {
    for (struct page *p = desktop.pages; p; p = p->next)
        if (p->slot == slot) return p;
    return 0;
}

/* The page an app is open in, a Shell the first of several, or NULL. */
static inline struct page *page_of(const struct app *app) {
    for (struct page *p = desktop.pages; app && p; p = p->next)
        if (p->app == app) return p;
    return 0;
}

/* The page on screen: it has the focus, and the keys and touches go to it. */
static inline struct page *front(void) { return desktop.panel ? 0 : desktop.selected; }

/* What the desktop calls a page: its title or address, or its app's name,
 * a Shell's with its number. */
const char *page_name(const struct page *);

/* A page on screen, or a panel over it. */
void page_host_show(struct page *p, enum panel next);

/* The page on screen, started again if it is parked: whether it could. */
bool page_host_select(struct page *p);

/* Each + starts another local Shell. Apps and Update have one instance. */
void page_host_open_app(const struct app *app, const char *name);

/* A new page for url, shown: its slot, or an error shown as a notice. */
int32_t page_host_open_url(const char *url);

static inline bool is_control(char c) { return (unsigned char)c < 32 || c == 127; }

/* Text for the top bar: control characters show as spaces. */
static inline void blank_controls(char *text) {
    for (; *text; ++text)
        if (is_control(*text)) *text = ' ';
}
#endif
