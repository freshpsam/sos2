#include "panels.h"
#include "wifi/setup.h"
#include "net/network.h"
#include "page_host.h"
#include "display.h"
#include "haptics.h"
#include "platform.h"
#include "widgets.h"

enum {
    BACK = 1,
    SCAN,
    CONNECT,
    FORGET,
    PASSWORD,
    SHOW,
    WPA2,
    WPA3,
    PREVIOUS,
    NEXT,
    SAVED,
    CARD = 100
};

/* The saved network spans the screen. Nearby networks use the same
 * paged card grid as open browser pages. The network detail controls
 * stay above the touch keyboard. */
enum {
    HEADER_Y = SURFACE_TOP + DESKTOP_GAP,
    TITLE_Y = HEADER_Y + DESKTOP_TITLE_OFFSET,
    NOTE_Y = TITLE_Y + (DESKTOP_TEXT_HEIGHT - DESKTOP_SMALL_HEIGHT) / 2,
    STATUS_Y = HEADER_Y + DESKTOP_STATUS_OFFSET,
    RIGHT_WIDTH = WIDE_BUTTON, /* Scan Networks; WPA2 and WPA3 */
    SAVED_Y = HEADER_Y + CONTROL_HEIGHT + DESKTOP_SPACE,
    CARD_HEIGHT = WIDGET_CARD_HEIGHT,
    CARD_PITCH = WIDGET_CARD_PITCH,
    GRID_ROWS = (SCREEN_HEIGHT - DESKTOP_SPACE - SAVED_Y + DESKTOP_GAP) / CARD_PITCH,
    LABEL_Y = SAVED_Y,
    FIELD_Y = LABEL_Y + DESKTOP_SMALL_HEIGHT + DESKTOP_GAP,
    ACTION_Y = FIELD_Y + CONTROL_HEIGHT + DESKTOP_SPACE,
    CARDS_MAX = WIDGET_CARD_COLUMNS * GRID_ROWS
};

static unsigned screen_w(void) { return page_host_surface_width(); }

static bool detail, editing, reveal;

static unsigned right_x(void) { return screen_w() - DESKTOP_MARGIN - RIGHT_WIDTH; }

static unsigned status_width(void) { return right_x() - DESKTOP_SPACE - DESKTOP_MARGIN; }

/* A pair's buttons: the first from the left margin, the second to the right
 * one. */
static unsigned pair_width(void) { return (screen_w() - 2 * DESKTOP_MARGIN - DESKTOP_GAP) / 2; }

static unsigned pair_second_x(void) { return DESKTOP_MARGIN + pair_width() + DESKTOP_GAP; }

/* The password field, then Show, a gap apart. */
static unsigned password_width(void) { return screen_w() - 2 * DESKTOP_MARGIN - BUTTON_PITCH; }

static unsigned show_x(void) { return DESKTOP_MARGIN + password_width() + DESKTOP_GAP; }

static unsigned security, page;
static int pressed = -1;
static char password_text[64];
static struct text_field password = {.text = password_text, .capacity = sizeof(password_text)};
static struct wifi_network selected, pressed_network;
static const char *message;
static void render_password(struct framebuffer *);
static void render_status(struct framebuffer *);

static void redraw_password(void) {
    page_host_redraw_region(DESKTOP_MARGIN, FIELD_Y, password_width(), CONTROL_HEIGHT,
                            render_password);
}

static void redraw_status(void) {
    page_host_redraw_region(DESKTOP_MARGIN - DESKTOP_INK_LEFT, STATUS_Y - DESKTOP_INK_ABOVE,
                            status_width() + DESKTOP_INK_LEFT, DESKTOP_INK_ROWS, render_status);
}

static void clear_password(void) {
    widget_field_clear(&password);
    reveal = false;
}

/* What the last full render drew: taps act on it, not on state the worker
 * changed since (a profile it saves turns Connect into Forget and moves the
 * nearby networks down a row). */
struct drawn_screen {
    bool valid, detail, forget, edit_password, saved;
    unsigned grid_y, grid_height;
    struct pager grid;
    struct wifi_network saved_network, card[CARDS_MAX];
};
static struct drawn_screen drawn;

bool desktop_wifi_editing(void) { return detail && editing; }

void desktop_wifi_hide_keyboard(void) { editing = false; }

void desktop_wifi_close(void) {
    clear_password();
    detail = editing = false;
    pressed = -1;
    page = 0;
    message = 0;
    drawn.valid = false;
}

static bool same_name(const struct wifi_network *a, const struct wifi_network *b) {
    return a->ssid_length == b->ssid_length && !memcmp(a->ssid, b->ssid, a->ssid_length);
}

/* The saved network has its own row on top, so the nearby list leaves it
 * out: any scanned network its credential serves, by choose()'s rule (the
 * same name with a mode in common). */
static bool listed(const struct wifi_setup_view *v, const struct wifi_network *network) {
    return !v->has_saved || !same_name(network, &v->saved) || !(network->modes & v->saved.modes);
}

static unsigned listed_count(const struct wifi_setup_view *v) {
    unsigned count = 0;
    for (unsigned i = 0; i < v->radio.count; ++i) count += listed(v, &v->radio.networks[i]);
    return count;
}

/* The nearby networks that show, below the saved one's row. */
static struct pager networks(const struct wifi_setup_view *v) {
    return widget_pager(&page, WIDGET_CARD_COLUMNS * (GRID_ROWS - v->has_saved), listed_count(v));
}

/* The list's index-th network, or NULL past its end. */
static const struct wifi_network *listed_network(const struct wifi_setup_view *v, unsigned index) {
    for (unsigned i = 0; i < v->radio.count; ++i)
        if (listed(v, &v->radio.networks[i]) && !index--) return &v->radio.networks[i];
    return 0;
}

/* The saved row stands for the scanned networks the list leaves out: its
 * page offers their modes too, as both of a transition network's. */
static struct wifi_network saved_row(const struct wifi_setup_view *v) {
    struct wifi_network network = v->saved;
    for (unsigned i = 0; i < v->radio.count; ++i)
        if (!listed(v, &v->radio.networks[i])) network.modes |= v->radio.networks[i].modes;
    return network;
}

static unsigned preferred(unsigned modes) {
    return modes & (1u << WIFI_WPA3_SAE)   ? WIFI_WPA3_SAE
           : modes & (1u << WIFI_WPA2_PSK) ? WIFI_WPA2_PSK
                                           : WIFI_OPEN;
}

static bool saved_selection(void) {
    const struct wifi_setup_view *v = wifi_setup_view();
    return v->has_saved && same_name(&selected, &v->saved) && (v->saved.modes & (1u << security));
}

/* A derived WPA2 key can reconnect but has no text for Show. Let the user
 * enter the passphrase without forgetting the working connection first. */
static bool key_only(void) {
    return security == WIFI_WPA2_PSK && !password.length && !editing &&
           saved_selection() && !wifi_setup_saved_password(0);
}

/* The field starts with the saved password when this network and mode are
 * the saved ones, so Show reveals it. */
static void load_saved(void) {
    clear_password();
    if (saved_selection())
        password.length = password.cursor = wifi_setup_saved_password(password.text);
}

/* Whether the page holds the saved network's own credential: its saved
 * password in the field, or an empty field for a WPA2 profile imported as a
 * PMK alone. Then the one action is Forget, otherwise Connect. */
static bool saved_credential(void) {
    if (!saved_selection()) return false;
    char saved[64];
    unsigned n = wifi_setup_saved_password(saved);
    bool same = n == password.length && !memcmp(saved, password.text, n);
    wipe(saved, sizeof(saved));
    return same;
}

static void choose(const struct wifi_network *network) {
    if (!network->modes) {
        message = "Security not supported";
        return;
    }
    selected = *network;
    security = preferred(network->modes);
    const struct wifi_setup_view *v = wifi_setup_view();
    if (v->has_saved && same_name(network, &v->saved) && (network->modes & v->saved.modes))
        security = preferred(v->saved.modes);
    load_saved();
    detail = true;
    editing = security != WIFI_OPEN && !saved_selection();
    message = 0;
}

static const struct wifi_network *network_at(unsigned action) {
    if (!drawn.valid || drawn.detail) return 0;
    if (action == SAVED) return drawn.saved ? &drawn.saved_network : 0;
    return action >= CARD && action - CARD < drawn.grid.count ? &drawn.card[action - CARD] : 0;
}

/* A finished scan that lists nothing: none found, or none but the saved one. */
static bool no_networks(const struct wifi_setup_view *v) {
    return !listed_count(v) && v->radio.scan_generation && v->radio.state != WIFI_RADIO_SCANNING;
}

/* A network with both modes offers the choice; one with a single mode
 * just names it. */
static bool both_modes(void) {
    return (selected.modes & (1u << WIFI_WPA2_PSK)) && (selected.modes & (1u << WIFI_WPA3_SAE));
}

static int hit(unsigned x, unsigned y) {
    if (!drawn.valid || x < DESKTOP_MARGIN || x >= screen_w() - DESKTOP_MARGIN) return -1;
    bool header = y >= HEADER_Y && y < HEADER_Y + CONTROL_HEIGHT, right = x >= right_x();
    if (!drawn.detail) {
        if (header && right) return SCAN;
        if (drawn.saved && y >= SAVED_Y && y < SAVED_Y + CARD_HEIGHT) return SAVED;
        if (y < drawn.grid_y || y >= drawn.grid_y + drawn.grid_height) return -1;
        int direction = widget_arrow_at(x);
        if (direction < 0 && drawn.grid.back) return PREVIOUS;
        if (direction > 0 && drawn.grid.next) return NEXT;
        int index = widget_card_at(x, y, drawn.grid_y);
        if (index >= 0 && (unsigned)index < drawn.grid.count) return CARD + index;
    } else {
        if (header && right && both_modes())
            return x < right_x() + BUTTON_WIDTH ? WPA2 : x >= right_x() + BUTTON_PITCH ? WPA3 : -1;
        if (y >= FIELD_Y && y < FIELD_Y + CONTROL_HEIGHT && security != WIFI_OPEN) {
            if (x < DESKTOP_MARGIN + password_width()) return PASSWORD;
            if (x >= show_x()) return drawn.edit_password ? PASSWORD : SHOW;
        }
        if (y >= ACTION_Y && y < ACTION_Y + CONTROL_HEIGHT) {
            if (x < DESKTOP_MARGIN + pair_width()) return drawn.forget ? FORGET : CONNECT;
            if (x >= pair_second_x()) return BACK;
        }
    }
    return -1;
}

static void action(unsigned action) {
    const struct wifi_setup_view *v = wifi_setup_view();
    message = 0;
    if (action == BACK) {
        clear_password();
        editing = false;
        detail = false;
    } else if (action == SCAN) {
        if (wifi_setup_scan()) page = 0;
        else message = "Wi-Fi is busy or unavailable";
    } else if (action == PASSWORD) {
        if (drawn.edit_password) reveal = false;
        editing = true;
        password.all = password.length != 0;
    } else if (action == SHOW) reveal = !reveal;
    else if (action == WPA2 || action == WPA3) {
        /* One passphrase serves both modes of a transition network: the field
         * keeps it, unless the new mode is the saved one. */
        unsigned mode = action == WPA2 ? WIFI_WPA2_PSK : WIFI_WPA3_SAE;
        if (mode != security) {
            security = mode;
            if (saved_selection()) load_saved();
            editing = !saved_selection();
        }
    } else if (action == PREVIOUS) {
        if (page) --page;
    } else if (action == NEXT) {
        if (networks(v).next) ++page;
    } else if (action == FORGET) {
        if (wifi_setup_forget()) {
            clear_password();
            editing = false;
            detail = false;
        } else message = "Could not forget; try again";
    } else if (action == CONNECT) {
        /* Enter also connects; with the saved credential, as it is saved. */
        bool saved = saved_credential();
        if (!v->storage && !v->session) message = "Storage unavailable";
        else if (!saved && security != WIFI_OPEN &&
                 password.length < (security == WIFI_WPA2_PSK ? 8u : 1u))
            message =
                security == WIFI_WPA2_PSK ? "Password: 8 to 63 characters" : "Enter the password";
        /* The field keeps the password, so Show/Hide still works; it is
         * wiped on leaving the network's page. */
        else if (wifi_setup_connect(&selected, security, (const unsigned char *)password.text,
                                    saved ? 0 : password.length, saved)) {
            editing = password.all = false;
            message = 0;
        } else message = "Wi-Fi is busy; try again";
    }
    page_host_redraw();
}

void desktop_wifi_pointer(const struct pointer_event *event, bool press, bool release) {
    if (event->cancelled) {
        pressed = -1;
        return;
    }
    int target = hit(event->x, event->y);
    if (press) {
        pressed = target;
        if (target >= 0 && target != PASSWORD) haptics_tap(); /* not for the field */
        const struct wifi_network *n = target >= 0 ? network_at((unsigned)target) : 0;
        if (n) pressed_network = *n;
    } else if (event->down && target != pressed) pressed = -1;
    if (release && target >= 0 && target == pressed) {
        const struct wifi_network *n = network_at((unsigned)target);
        if (n) {
            if (!memcmp(n, &pressed_network, sizeof(*n))) choose(n);
            page_host_redraw();
        }
        /* Forget acts on whatever is saved now: if the worker saved or
         * replaced a profile since the page was drawn, show the page again
         * instead. */
        else if ((target == CONNECT || target == FORGET) &&
                 (target == FORGET) != saved_credential())
            page_host_redraw();
        else if (target < CARD) action((unsigned)target);
    }
    if (!event->down) pressed = -1;
}

void desktop_wifi_key(const struct user_event *event, char text) {
    if (!detail || !(event->flags & USER_EVENT_DOWN)) return;
    if (event->code == 28 || event->code == 96) {
        action(CONNECT);
        return;
    }
    if (!editing || security == WIFI_OPEN) return;
    bool was_saved = saved_credential();
    const char *error = 0, *previous = message;
    enum field_change change = widget_field_key(&password, event, text, &error);
    if (change == FIELD_SAME) return;
    if (change != FIELD_MOVED)
        message = change == FIELD_FULL ? "Password limit: 63 characters" : error;
    /* Changing the saved password turns Forget into Connect, and back. */
    if (was_saved != saved_credential()) page_host_redraw();
    else {
        redraw_password();
        if (message != previous) redraw_status();
    }
}

static void name_text(char *out, unsigned capacity, const struct wifi_network *network) {
    const char *last = out + capacity - 1;
    for (unsigned i = 0; i < network->ssid_length && out < last; ++i) {
        unsigned char c = network->ssid[i];
        if (c >= 32 && c < 127 && c != '\\') *out++ = (char)c;
        else if (last - out < 4) break;
        else out = hex_digits(stpcpy(out, "\\x"), c, 2);
    }
    *out = 0;
}

static const char *mode_label(unsigned modes) {
    return modes == ((1u << WIFI_WPA2_PSK) | (1u << WIFI_WPA3_SAE)) ? "WPA2 / WPA3"
           : modes & (1u << WIFI_WPA3_SAE)                          ? "WPA3"
           : modes & (1u << WIFI_WPA2_PSK)                          ? "WPA2"
           : modes == 1                                             ? "Open network"
                                                                    : "Unsupported security";
}

/* A network's card, width pixels wide: its name, as much as fits, and its
 * security under it; the saved network's says so on the right. */
static void card(struct framebuffer *s, unsigned x, unsigned y, unsigned width,
                 const struct wifi_network *network, bool saved) {
    char name[129];
    name_text(name, sizeof(name), network);
    widget_card(s, x, y, width, name, mode_label(network->modes), !network->modes);
    if (saved)
        desktop_text_right(s, x + width - DESKTOP_INSET, y + WIDGET_CARD_DETAIL,
                           wifi_setup_view()->session ? "SESSION" : "SAVED", DESKTOP_ACCENT);
}

static void render_password(struct framebuffer *s) {
    if (!drawn.valid || !detail) return;
    struct text_field none = {.text = "Not stored", .length = 10};
    widget_field_render(s, drawn.edit_password ? &none : &password, DESKTOP_MARGIN, FIELD_Y,
                        password_width(), editing, !reveal && !drawn.edit_password);
}

static const char *status_text(void) {
    const struct wifi_setup_view *v = wifi_setup_view();
    if (message) return message;
    if (v->message) return v->message;
    switch (v->radio.state) {
        case WIFI_RADIO_STARTING: return "Starting Wi-Fi...";
        case WIFI_RADIO_SCANNING: return "Scanning...";
        case WIFI_RADIO_CONNECTING: return "Connecting...";
        case WIFI_RADIO_CONNECTED:
            if (detail && (!same_name(&selected, &v->radio.current) ||
                           !(v->radio.current.modes & (1u << security))))
                return "Not connected";
            if (!network_address()) return "Getting IP address...";
            if (!v->radio.current.channel) return "Connected";
            return v->radio.current.channel > 14 ? "Connected (5 GHz)" : "Connected (2.4 GHz)";
        case WIFI_RADIO_IDLE:
            if (detail) return "Not connected";
            return v->has_saved || v->radio.scan_generation ? "Select a network" : "Ready";
        case WIFI_RADIO_FAILED: return v->radio.message ? v->radio.message : "Could not connect";
        default: return "Wi-Fi unavailable";
    }
}

static void render_status(struct framebuffer *s) {
    if (!drawn.valid) return;
    desktop_clear_line(s, DESKTOP_MARGIN, STATUS_Y, (int)status_width(), 1, DESKTOP_BACKGROUND);
    gfx_text_within(s, DESKTOP_MARGIN, STATUS_Y, status_text(), 1, DESKTOP_TEXT, status_width());
}

void desktop_wifi_render(struct framebuffer *s) {
    const struct wifi_setup_view *v = wifi_setup_view();
    unsigned w = screen_w();
    if (!detail) {
        gfx_text(s, DESKTOP_MARGIN, TITLE_Y, "WI-FI", DESKTOP_SCALE, DESKTOP_TEXT);
        if (v->radio.scan_truncated)
            desktop_text_right(s, right_x() - DESKTOP_SPACE, NOTE_Y,
                               "SOME NETWORKS COULD NOT BE LISTED", DESKTOP_MUTED);
        widget_button(s, right_x(), HEADER_Y, RIGHT_WIDTH, "SCAN NETWORKS", false);
        if (v->has_saved) card(s, DESKTOP_MARGIN, SAVED_Y, w - 2 * DESKTOP_MARGIN, &v->saved, true);
        unsigned top = v->has_saved ? SAVED_Y + CARD_PITCH : SAVED_Y;
        drawn = (struct drawn_screen){.valid = true,
                                      .saved = v->has_saved,
                                      .saved_network = saved_row(v),
                                      .grid = networks(v),
                                      .grid_y = top,
                                      .grid_height = WIDGET_GRID_HEIGHT(GRID_ROWS - v->has_saved)};
        for (unsigned i = 0; i < drawn.grid.count; ++i) {
            const struct wifi_network *network = listed_network(v, drawn.grid.first + i);
            struct widget_column col = widget_card_column(i % WIDGET_CARD_COLUMNS);
            card(s, col.x, top + i / WIDGET_CARD_COLUMNS * CARD_PITCH, col.width, network, false);
            drawn.card[i] = *network;
        }
        /* The status says "Scanning..."; only a finished scan's empty result shows here. */
        if (no_networks(v))
            gfx_text(s, WIDGET_GRID_LEFT, (int)top + 4,
                     v->has_saved && v->radio.count ? "NO OTHER NETWORKS FOUND"
                                                    : "NO NETWORKS FOUND",
                     1, DESKTOP_MUTED);
        widget_arrows(s, top, drawn.grid_height, drawn.grid.back, drawn.grid.next);
    } else {
        /* An inset before the buttons leaves room even at 640 for two
         * lines of 64 small characters, a fully escaped 32-byte name. */
        char name[129];
        name_text(name, sizeof(name), &selected);
        unsigned x = DESKTOP_MARGIN, room = right_x() - DESKTOP_INSET - x;
        if ((unsigned)gfx_text_width(name, DESKTOP_SCALE) <= room)
            gfx_text(s, (int)x, TITLE_Y, name, DESKTOP_SCALE, DESKTOP_TEXT);
        else if (strlen(name) <= room / 6)
            gfx_text(s, x, NOTE_Y, name, 1, DESKTOP_TEXT);
        else {
            gfx_text_within(s, (int)x, TITLE_Y - 2, name, 1, DESKTOP_TEXT, room);
            gfx_text_within(s, (int)x, TITLE_Y + 8, name + room / 6, 1, DESKTOP_TEXT, room);
        }
        if (both_modes()) {
            widget_button(s, right_x(), HEADER_Y, BUTTON_WIDTH, "WPA2", security == WIFI_WPA2_PSK);
            widget_button(s, right_x() + BUTTON_PITCH, HEADER_Y, BUTTON_WIDTH, "WPA3",
                          security == WIFI_WPA3_SAE);
        } else
            desktop_text_right(s, w - DESKTOP_MARGIN, NOTE_Y, mode_label(selected.modes),
                               DESKTOP_MUTED);
        drawn = (struct drawn_screen){.valid = true, .detail = true, .forget = saved_credential(),
                                      .edit_password = key_only()};
        if (security != WIFI_OPEN) {
            gfx_text(s, DESKTOP_MARGIN, LABEL_Y, "PASSWORD", 1, DESKTOP_MUTED);
            render_password(s);
            widget_button(s, show_x(), FIELD_Y, BUTTON_WIDTH,
                          drawn.edit_password ? "EDIT" : reveal ? "HIDE" : "SHOW", false);
        } else
            gfx_text(s, DESKTOP_MARGIN, FIELD_Y + (CONTROL_HEIGHT - DESKTOP_SMALL_HEIGHT) / 2,
                     "OPEN NETWORK / NO PASSWORD", 1, DESKTOP_MUTED);
        widget_button(s, DESKTOP_MARGIN, ACTION_Y, pair_width(),
                      drawn.forget ? "FORGET" : "CONNECT", false);
        widget_button(s, pair_second_x(), ACTION_Y, w - DESKTOP_MARGIN - pair_second_x(), "BACK",
                      false);
    }
    render_status(s);
}
