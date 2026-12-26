#include "panels.h"
#include "apps.h"
#include "display.h"
#include "haptics.h"
#include "page.h"
#include "platform.h"
#include "widgets.h"

enum desktop_list { WEB_LIST, SHELL_DOCK, APP_DOCK, LIST_COUNT };
static unsigned list_page[LIST_COUNT];

/* The two docks share a ten-tile grid. A + follows the visible Shells. */
enum {
    ADDRESS_Y = SURFACE_TOP + DESKTOP_GAP,
    LIST_TOP = ADDRESS_Y + CONTROL_HEIGHT + DESKTOP_SPACE,
    LIST_ROWS = 3,
    LIST_HEIGHT = WIDGET_GRID_HEIGHT(LIST_ROWS),
    LIST_BOTTOM = LIST_TOP + LIST_HEIGHT,
    DOCK_SLOTS = 10,
    SHELL_SLOTS = DOCK_SLOTS - 1,
    BAND_TOP = LIST_BOTTOM + DESKTOP_GAP,
    APP_Y = LIST_BOTTOM + DESKTOP_SPACE,
    DOCK_HEIGHT = (SCREEN_HEIGHT - APP_Y - 2 * DESKTOP_SPACE) / 2,
    SHELL_Y = APP_Y + DOCK_HEIGHT + DESKTOP_SPACE
};

/* What a tap on the home screen is on. */
enum {
    ACTION_ADDRESS,
    ACTION_OPEN,
    ACTION_SHELL,
    ACTION_PREVIOUS, /* + desktop_list */
    ACTION_NEXT = ACTION_PREVIOUS + LIST_COUNT,
    ACTION_APP = ACTION_NEXT + LIST_COUNT, /* + tile */
    ACTION_PAGE = ACTION_APP + DOCK_SLOTS /* + slot */
};

static bool address_edit;
static char address_text[USER_BROWSER_URL_MAX + 1];
static struct text_field address = {.text = address_text, .capacity = sizeof(address_text)};

static int list_drag_y;
static bool list_dragging;

static int pressed_action = -1;

/* The app a launcher press is on: an install or removal while the finger is
 * down can give its index to another app. */
static const struct app *pressed_app;

static unsigned page_size(enum desktop_list list) {
    if (list == WEB_LIST) return LIST_ROWS * WIDGET_CARD_COLUMNS;
    return list == SHELL_DOCK ? SHELL_SLOTS : DOCK_SLOTS;
}

static struct pager pager(enum desktop_list list) {
    unsigned count = 0;
    if (list == APP_DOCK) count = apps_count();
    else {
        for (const struct page *p = desktop.pages; p; p = p->next)
            if (list == WEB_LIST ? !p->app : p->shell_number != 0) ++count;
    }
    return widget_pager(&list_page[list], page_size(list), count);
}

static void turn_page(enum desktop_list list, int direction) {
    struct pager row = pager(list);
    if (direction < 0 && row.back) --list_page[list];
    else if (direction > 0 && row.next) ++list_page[list];
    else return;
    page_host_redraw();
}

void desktop_home_turn_to(const struct page *p) {
    if (p->app && !p->shell_number) return;
    enum desktop_list list = p->app ? SHELL_DOCK : WEB_LIST;
    unsigned index = 0;
    for (const struct page *q = desktop.pages; q != p; q = q->next)
        if (q->app == p->app) ++index;
    list_page[list] = index / page_size(list);
}

/* The address field spans the width but for Open. It never moves. */
static unsigned address_width(void) {
    return page_host_surface_width() - 2 * DESKTOP_MARGIN - BUTTON_PITCH;
}

static unsigned open_x(void) { return DESKTOP_MARGIN + address_width() + DESKTOP_GAP; }

void desktop_home_address_render(struct framebuffer *screen) {
    widget_field_render(screen, &address, DESKTOP_MARGIN, ADDRESS_Y, address_width(), address_edit,
                        false);
}

static void address_damage(void) {
    page_host_redraw_region(DESKTOP_MARGIN, ADDRESS_Y, address_width(), CONTROL_HEIGHT,
                            desktop_home_address_render);
}

bool desktop_home_editing(void) { return address_edit; }

void desktop_home_hide_keyboard(void) { address_edit = false; }

void desktop_home_edit_address(void) {
    address_edit = address.all = true;
    address_damage();
}

void desktop_home_close(void) {
    list_dragging = address_edit = false;
    pressed_action = -1;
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

bool desktop_home_url(const char *text, char out[USER_BROWSER_URL_MAX + 1]) {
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

static void open_address(void) {
    char target[USER_BROWSER_URL_MAX + 1];
    if (desktop_home_url(address.text, target)) page_host_open_url(target);
    else desktop_bar_error("ENTER A VALID WEB ADDRESS");
}

/* Only narrow the gaps when ten full-size icons would otherwise not fit. */
static struct widget_column dock_column(unsigned tile) {
    unsigned room = page_host_surface_width() - 2 * WIDGET_GRID_LEFT;
    unsigned gap = (room - DOCK_SLOTS * APP_ICON_SIZE) / (DOCK_SLOTS - 1);
    return widget_grid_column(tile, DOCK_SLOTS, gap < DESKTOP_GAP ? gap : DESKTOP_GAP);
}

static int paging_hit(enum desktop_list list, unsigned x) {
    int direction = widget_arrow_at(x);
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
        struct widget_column cell = dock_column(tile);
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
    for (const struct page *p = desktop.pages; p; p = p->next)
        if (p->shell_number && !index--) return ACTION_PAGE + (int)p->slot;
    return -1;
}

static int page_hit(unsigned x, unsigned y) {
    int at = widget_card_at(x, y, LIST_TOP);
    if (at < 0 || (unsigned)at >= page_size(WEB_LIST)) return -1;
    unsigned index = pager(WEB_LIST).first + (unsigned)at;
    for (struct page *p = desktop.pages; p; p = p->next)
        if (!p->app && !index--) return (int)p->slot;
    return -1;
}

static void action(unsigned action) {
    if (action >= ACTION_PAGE) page_host_select(page(action - ACTION_PAGE));
    else if (action >= ACTION_APP) page_host_open_app(dock_app(action - ACTION_APP), "APP");
    else if (action >= ACTION_NEXT) turn_page(action - ACTION_NEXT, 1);
    else if (action >= ACTION_PREVIOUS) turn_page(action - ACTION_PREVIOUS, -1);
    else if (action == ACTION_SHELL) page_host_open_app(apps_shell(), "SHELL");
    else if (action == ACTION_OPEN) open_address();
    else desktop_home_edit_address();
}

void desktop_home_pointer(const struct pointer_event *event, bool press, bool release) {
    if (event->cancelled) {
        pressed_action = -1;
        list_dragging = false;
        return;
    }
    unsigned x = event->x, y = event->y;
    int hit = -1;
    if (y >= APP_Y && y < APP_Y + DOCK_HEIGHT) hit = launcher_hit(APP_DOCK, x);
    else if (y >= SHELL_Y && y < SHELL_Y + DOCK_HEIGHT) hit = launcher_hit(SHELL_DOCK, x);
    else if (y >= ADDRESS_Y && y < ADDRESS_Y + CONTROL_HEIGHT) {
        if (x >= DESKTOP_MARGIN && x < DESKTOP_MARGIN + address_width()) hit = ACTION_ADDRESS;
        else if (in_button(x, open_x())) hit = ACTION_OPEN;
    } else if (y >= LIST_TOP && y < LIST_BOTTOM) {
        hit = paging_hit(WEB_LIST, x);
        int slot = page_hit(x, y);
        if (slot >= 0) hit = ACTION_PAGE + slot;
    }
    const struct app *app =
        hit >= ACTION_APP && hit < ACTION_PAGE ? dock_app((unsigned)(hit - ACTION_APP)) : 0;
    if (press) {
        pressed_action = hit;
        pressed_app = app;
        if (hit >= 0 && hit != ACTION_ADDRESS) haptics_tap(); /* a button, not the field */
        list_dragging = y >= LIST_TOP && y < LIST_BOTTOM && x >= WIDGET_GRID_LEFT &&
                        x < page_host_surface_width() - WIDGET_GRID_LEFT;
        list_drag_y = (int)event->y;
    }
    if (list_dragging && (event->down || release)) {
        int dy = list_drag_y - (int)event->y;
        if (dy > 12 || dy < -12) {
            pressed_action = -1;
            if (dy >= WIDGET_CARD_PITCH || dy <= -WIDGET_CARD_PITCH) {
                turn_page(WEB_LIST, dy);
                list_dragging = false;
            }
        }
    }
    if ((event->down && hit != pressed_action) || app != pressed_app) pressed_action = -1;
    if (release && hit >= 0 && hit == pressed_action) action((unsigned)hit);
    if (!event->down) {
        pressed_action = -1;
        list_dragging = false;
    }
}

void desktop_home_wheel(unsigned y, int32_t dy) {
    if (address_edit || !dy) return;
    turn_page(y >= SHELL_Y ? SHELL_DOCK : y >= APP_Y ? APP_DOCK : WEB_LIST, dy < 0 ? 1 : -1);
}

void desktop_home_key(const struct user_event *event, char text) {
    if (!(event->flags & USER_EVENT_DOWN)) return;
    if (event->code == 1) address_edit = false;
    if (!address_edit) return;
    if (event->code == 28 || event->code == 96) {
        action(ACTION_OPEN);
        return;
    }
    const char *error = 0;
    enum field_change change = widget_field_key(&address, event, text, &error);
    if (change == FIELD_SAME) return;
    address_damage();
    /* An edit takes the last error away. */
    if (error || change != FIELD_MOVED) desktop_bar_error(error);
}

static void page_list_render(struct framebuffer *screen) {
    struct pager grid = pager(WEB_LIST);
    widget_arrows(screen, LIST_TOP, LIST_HEIGHT, grid.back, grid.next);
    unsigned index = 0, shown = 0;
    for (struct page *p = desktop.pages; p && shown < grid.count; p = p->next) {
        if (p->app || index++ < grid.first) continue;
        const char *label = page_name(p);
        struct widget_column card = widget_card_column(shown % WIDGET_CARD_COLUMNS);
        widget_card(screen, card.x, LIST_TOP + shown / WIDGET_CARD_COLUMNS * WIDGET_CARD_PITCH,
                    card.width, label[0] ? label : "LOADING PAGE...", p->browser.url, p->parked);
        ++shown;
    }
}

static void dock_tile(struct framebuffer *s, unsigned tile, unsigned y, const char *glyph,
                      const char *name, uint32_t color, bool enabled, bool active,
                      const uint32_t *pixels) {
    struct widget_column cell = dock_column(tile);
    unsigned x = cell.x, width = cell.width, icon_y = y + DESKTOP_GAP;
    unsigned label_y = icon_y + APP_ICON_SIZE + DESKTOP_GAP;
    uint32_t ink = enabled ? DESKTOP_TEXT : DESKTOP_MUTED;
    gfx_rect(s, x, y, width, DOCK_HEIGHT, enabled ? DESKTOP_BUTTON : DESKTOP_DISABLED);
    unsigned icon_x = x + (width - APP_ICON_SIZE) / 2;
    if (pixels) gfx_image(s, icon_x, icon_y, APP_ICON_SIZE, APP_ICON_SIZE, pixels);
    else {
        gfx_rect(s, icon_x, icon_y, APP_ICON_SIZE, APP_ICON_SIZE, color);
        desktop_label(s, x, icon_y, width, APP_ICON_SIZE, glyph, glyph[1] ? 4 : 6, ink);
    }
    unsigned label = gfx_text_width(name, 1);
    if (label <= width) gfx_text(s, x + (width - label) / 2, label_y, name, 1, ink);
    else gfx_text_within(s, x + (width % 6 + 1) / 2, label_y, name, 1, ink, width);
    if (active)
        gfx_rect(s, x + (width - 24) / 2, y + DOCK_HEIGHT - DESKTOP_GAP - 3, 24, 3, DESKTOP_ACCENT);
}

static void launcher_render(struct framebuffer *screen) {
    gfx_rect(screen, 0, BAND_TOP, (int)page_host_surface_width(), SCREEN_HEIGHT - BAND_TOP,
             DESKTOP_BAND);
    struct pager shells = pager(SHELL_DOCK), apps = pager(APP_DOCK);
    widget_arrows(screen, APP_Y, DOCK_HEIGHT, apps.back, apps.next);
    widget_arrows(screen, SHELL_Y, DOCK_HEIGHT, shells.back, shells.next);
    unsigned index = 0, shown = 0;
    for (const struct page *p = desktop.pages; p && shown < shells.count; p = p->next) {
        if (!p->shell_number || index++ < shells.first) continue;
        dock_tile(screen, shown++, SHELL_Y, ">_", page_name(p), DESKTOP_BACKGROUND, true, true, 0);
    }
    dock_tile(screen, shells.count, SHELL_Y, "+", "Shell", 0x17695f, true, false, 0);

    static const uint32_t colors[] = {0x285f78, 0x17695f, 0x73548c, 0x885238, 0x355996};
    const struct app *app = app_at(apps.first);
    for (unsigned i = 0; app && i < apps.count; ++i, app = app->next) {
        unsigned hue = 0;
        for (const char *p = app->id; *p; ++p) hue = hue * 31 + *p;
        uint32_t color =
            app->runnable ? colors[hue % (sizeof(colors) / sizeof(*colors))] : 0x36464d;
        char glyph[] = {app->icon, 0};
        dock_tile(screen, i, APP_Y, glyph, app->name, color, app->runnable, page_of(app) != 0,
                  app->pixels);
    }
}

void desktop_home_render(struct framebuffer *screen) {
    desktop_home_address_render(screen);
    widget_button(screen, open_x(), ADDRESS_Y, BUTTON_WIDTH, "OPEN", false);
    page_list_render(screen);
    launcher_render(screen);
}
