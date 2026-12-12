#include "desktop_wifi.h"
#include "wifi_setup.h"
#include "remote_desktop.h"
#include "page_host.h"
#include "display.h"
#include "screen_keyboard.h"
#include "haptics.h"
#include "platform.h"

enum {
    BACK = 1,
    SCAN,
    REMOTE,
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

/* Bands across the width under the top bar, in the desktop's measures
 * (page_host.h). The list: the title with the status under it, which has
 * the address once connected (while the remote desktop is on, whatever the
 * network is: a viewer connects to it), and on the right Remote, then Scan
 * Networks; the saved network across the width; then the nearby networks
 * as cards, as many columns as fit cards CARD_MIN wide and as many rows as
 * fit above a line of small text (the page of several) over Previous and
 * Next. A network's page: its name with the status under it and, for a
 * network with both, WPA2 and WPA3 on the right; then the password and Show
 * on one row; then Connect (or Forget) and Back, to the list, which the
 * keyboard (from y 266) leaves in view. Previous and Next, and Connect and
 * Back, are a pair: each half the width between the margins, a group's
 * space apart. Remote is the remote desktop's switch (remote_desktop.h):
 * while on, its label shows the password once ready. */
enum {
    HEADER_Y = SURFACE_TOP + DESKTOP_GAP,
    TITLE_Y = HEADER_Y + 2,
    STATUS_Y = HEADER_Y + 20,
    STATUS_HEIGHT = 16,
    RIGHT_WIDTH = WIDE_BUTTON, /* Scan Networks; WPA2 and WPA3 */
    SAVED_Y = HEADER_Y + CONTROL_HEIGHT + DESKTOP_SPACE,
    CARD_HEIGHT = PAGE_CARD_HEIGHT,
    CARD_PITCH = PAGE_CARD_PITCH,
    PAGING_Y = SURFACE_TOP + USER_SURFACE_HEIGHT - DESKTOP_SPACE - CONTROL_HEIGHT,
    NOTE_Y = PAGING_Y - DESKTOP_GAP - 7, /* small text, a gap above the buttons */
    LABEL_Y = SAVED_Y,
    FIELD_Y = LABEL_Y + 7 + DESKTOP_GAP,
    ACTION_Y = FIELD_Y + CONTROL_HEIGHT + DESKTOP_SPACE,
    /* Most cards a page shows: the widest desktop's columns in every row
     * above Previous and Next, as without a saved network. */
    CARDS_MAX = PAGE_CARD_COLUMNS(USER_SURFACE_WIDTH_MAX) * ((PAGING_Y - SAVED_Y) / CARD_PITCH)
};

static unsigned screen_w(void) { return page_host_surface_width(); }

static bool visible, detail, editing, reveal, all;

static unsigned right_x(void) { return screen_w() - DESKTOP_MARGIN - RIGHT_WIDTH; }

/* Remote, on the list, left of Scan Networks. */
static unsigned remote_x(void) { return right_x() - BUTTON_PITCH; }

/* The title, a network's name and the status: all but the right-hand
 * buttons and a gap. */
static unsigned status_width(void) {
    return (detail ? right_x() : remote_x()) - DESKTOP_SPACE - DESKTOP_MARGIN;
}

/* A pair's buttons: the first from the left margin, the second to the right
 * one. */
static unsigned pair_width(void) { return (screen_w() - 2 * DESKTOP_MARGIN - DESKTOP_SPACE) / 2; }

static unsigned pair_second_x(void) { return screen_w() - DESKTOP_MARGIN - pair_width(); }

/* The password field, then Show, a gap apart. */
static unsigned password_width(void) { return screen_w() - 2 * DESKTOP_MARGIN - BUTTON_PITCH; }

static unsigned show_x(void) { return DESKTOP_MARGIN + password_width() + DESKTOP_GAP; }

static unsigned security, length, cursor, offset, page;
static int pressed = -1;
static char password[64];
static struct wifi_network selected, pressed_network;
static const char *message;
static char ip_address[16];
static void render_password(struct framebuffer *, unsigned, unsigned);
static void render_status(struct framebuffer *, unsigned, unsigned);

static void redraw_password(void) {
    page_host_redraw_region(DESKTOP_MARGIN, FIELD_Y, password_width(), CONTROL_HEIGHT,
                            render_password);
}

static void redraw_status(void) {
    page_host_redraw_region(DESKTOP_MARGIN, STATUS_Y, status_width(), STATUS_HEIGHT, render_status);
}

/* Typing over a selection empties the text and keeps Show/Hide as drawn. */
static void clear_text(void) {
    wifi_secret_clear(password, sizeof(password));
    length = cursor = offset = 0;
    all = false;
}

static void clear_password(void) {
    clear_text();
    reveal = false;
}

/* What the last full render drew: taps act on it, not on state the worker
 * changed since (a profile it saves turns Connect into Forget and moves the
 * nearby networks down a row). */
struct drawn_screen {
    bool valid, detail, forget, edit_password, saved, previous, next;
    unsigned cards, grid_y, per_page;
    struct wifi_network saved_network, card[CARDS_MAX];
};
static struct drawn_screen drawn;

bool desktop_wifi_visible(void) { return visible; }

bool desktop_wifi_editing(void) { return visible && detail && editing; }

void desktop_wifi_hide_keyboard(void) { editing = false; }

void desktop_wifi_close(void) {
    clear_password();
    visible = detail = editing = false;
    pressed = -1;
    message = 0;
    drawn.valid = false;
}

void desktop_wifi_open(void) {
    desktop_wifi_close();
    visible = true;
    page = 0;
    page_host_redraw();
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
    return security == WIFI_WPA2_PSK && !length && !editing &&
           saved_selection() && !wifi_setup_saved_password(0);
}

/* The field starts with the saved password when this network and mode are
 * the saved ones, so Show reveals it. */
static void load_saved(void) {
    clear_password();
    if (saved_selection()) length = cursor = wifi_setup_saved_password(password);
}

/* Whether the page holds the saved network's own credential: its saved
 * password in the field, or an empty field for a WPA2 profile imported as a
 * PMK alone. Then the one action is Forget, otherwise Connect. */
static bool saved_credential(void) {
    if (!saved_selection()) return false;
    char saved[64];
    unsigned n = wifi_setup_saved_password(saved);
    bool same = n == length && !memcmp(saved, password, n);
    wifi_secret_clear(saved, sizeof(saved));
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
    return action >= CARD && action - CARD < drawn.cards ? &drawn.card[action - CARD] : 0;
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
        if (header && x >= remote_x() && x < remote_x() + BUTTON_WIDTH) return REMOTE;
        if (drawn.saved && y >= SAVED_Y && y < SAVED_Y + CARD_HEIGHT) return SAVED;
        if (y >= drawn.grid_y && y < PAGING_Y) {
            int index = page_host_card_at(x, y, drawn.grid_y);
            if (index >= 0 && (unsigned)index < drawn.cards) return CARD + index;
        }
        if (y >= PAGING_Y && y < PAGING_Y + CONTROL_HEIGHT) {
            if (x < DESKTOP_MARGIN + pair_width() && drawn.previous) return PREVIOUS;
            if (x >= pair_second_x() && drawn.next) return NEXT;
        }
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
    } else if (action == REMOTE) {
        if (!remote_desktop_set(!remote_desktop_on())) message = "Remote desktop unavailable";
    } else if (action == SCAN) {
        if (wifi_setup_scan()) page = 0;
        else message = "Wi-Fi is busy or unavailable";
    } else if (action == PASSWORD) {
        if (drawn.edit_password) reveal = false;
        editing = true;
        all = length != 0;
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
        if ((page + 1) * drawn.per_page < listed_count(v)) ++page;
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
        else if (!saved && security != WIFI_OPEN && length < (security == WIFI_WPA2_PSK ? 8u : 1u))
            message =
                security == WIFI_WPA2_PSK ? "Password: 8 to 63 characters" : "Enter the password";
        /* The field keeps the password, so Show/Hide still works; it is
         * wiped on leaving the network's page. */
        else if (wifi_setup_connect(&selected, security, (const unsigned char *)password,
                                    saved ? 0 : length, saved)) {
            editing = all = false;
            message = 0;
        } else message = "Wi-Fi is busy; try again";
    }
    page_host_redraw();
}

void desktop_wifi_pointer(const struct pointer_event *event, bool press, bool release) {
    if (!visible) return;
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
    if (!visible || !detail || !(event->flags & USER_EVENT_DOWN)) return;
    if (event->code == 28 || event->code == 96) {
        action(CONNECT);
        return;
    }
    if (!editing || security == WIFI_OPEN) return;
    if (event->code == 30 && (event->modifiers & USER_KEY_CTRL)) {
        all = true;
        redraw_password();
        return;
    }
    if (event->code == 105 || event->code == 106 || event->code == 102 || event->code == 107) {
        if (event->code == 102) cursor = 0;
        else if (event->code == 107) cursor = length;
        else if (event->code == 105 && cursor) --cursor;
        else if (event->code == 106 && cursor < length) ++cursor;
        all = false;
        redraw_password();
        return;
    }
    if (!text) text = screen_keyboard_text(event);
    if (event->code == 14 || event->code == 111 || (text >= 32 && text < 127)) {
        const char *previous_message = message;
        bool was_saved = saved_credential();
        if (all) {
            clear_text();
        } else if (event->code == 14 && cursor) {
            memmove(password + cursor - 1, password + cursor, length - cursor + 1);
            --cursor;
            password[length--] = 0;
        } else if (event->code == 111 && cursor < length) {
            memmove(password + cursor, password + cursor + 1, length - cursor);
            password[length--] = 0;
        }
        if (text >= 32 && text < 127 && event->code != 14 && event->code != 111) {
            if (length < 63) {
                memmove(password + cursor + 1, password + cursor, length - cursor + 1);
                password[cursor++] = text;
                ++length;
                message = 0;
            } else message = "Password limit: 63 characters";
        } else message = 0;
        /* Changing the saved password turns Forget into Connect, and back. */
        if (was_saved != saved_credential()) page_host_redraw();
        else {
            redraw_password();
            if (previous_message != message) redraw_status();
        }
    }
}

static void name_text(char *out, unsigned capacity, const struct wifi_network *network) {
    unsigned used = 0;
    for (unsigned i = 0; i < network->ssid_length && used + 1 < capacity; ++i) {
        unsigned char c = network->ssid[i];
        if (c >= 32 && c < 127 && c != '\\') out[used++] = (char)c;
        else {
            if (used + 4 >= capacity) break;
            out[used++] = '\\';
            out[used++] = 'x';
            out[used++] = "0123456789abcdef"[c >> 4];
            out[used++] = "0123456789abcdef"[c & 15];
        }
    }
    out[used] = 0;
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
    page_host_card(s, x, y, width, name, mode_label(network->modes), !network->modes);
    if (saved) {
        const char *badge = wifi_setup_view()->session ? "SESSION" : "SAVED";
        gfx_text(s, x + width - DESKTOP_INSET - gfx_text_width(badge, 1), y + 35, badge,
                 1, DESKTOP_ACCENT);
    }
}

static void render_password(struct framebuffer *s, unsigned x, unsigned y) {
    if (!visible || !detail) return;
    unsigned width = password_width(), shown = (width - 2 * DESKTOP_INSET) / 12;
    if (cursor < offset) offset = cursor;
    if (cursor > offset + shown - 1) offset = cursor - (shown - 1);
    char line[sizeof(password)] = {0};
    for (unsigned i = 0; i < shown && offset + i < length; ++i)
        line[i] = reveal ? password[offset + i] : '*';
    page_host_text_field(s, x, y, width, drawn.edit_password ? "Not stored" : line,
                         editing && all, editing ? (int)(cursor - offset) : -1);
    wifi_secret_clear(line, sizeof(line));
}

/* A message, else the state; none once connected with an address, which
 * shows instead ("Connected" would say less). */
static const char *status_text(bool address) {
    const struct wifi_setup_view *v = wifi_setup_view();
    if (message) return message;
    if (v->message) return v->message;
    switch (v->radio.state) {
        case WIFI_RADIO_STARTING: return "Starting Wi-Fi...";
        case WIFI_RADIO_SCANNING: return "Scanning...";
        case WIFI_RADIO_CONNECTING: return "Connecting...";
        case WIFI_RADIO_CONNECTED: return address ? 0 : "Getting IP address...";
        case WIFI_RADIO_IDLE:
            return v->has_saved || v->radio.scan_generation ? "Select a network" : "Ready";
        case WIFI_RADIO_FAILED: return v->radio.message ? v->radio.message : "Could not connect";
        default: return "Wi-Fi unavailable";
    }
}

/* Under the title or the network's name, on one line: the address once
 * connected, then any message (a failed attempt that fell back to the saved
 * network, say), otherwise the status. A hardware failure longer than the
 * room keeps its start. */
static void render_status(struct framebuffer *s, unsigned x, unsigned y) {
    if (!visible) return;
    gfx_rect(s, x, y, status_width(), STATUS_HEIGHT, 0x17232c);
    /* A viewer connects to the address over any network, an Ethernet too. */
    bool address = ip_address[0] &&
                   (wifi_setup_view()->radio.state == WIFI_RADIO_CONNECTED || remote_desktop_on());
    const char *text = status_text(address);
    int left = (int)x, right = (int)(x + status_width());
    if (address) {
        gfx_text(s, left, (int)y + 4, "IP:", 1, 0xb9c9d0);
        gfx_text(s, left + 24, (int)y + 4, ip_address, 1, 0xf1f5f6);
        left += 24 + gfx_text_width(ip_address, 1) + 12;
    }
    if (!text || right <= left) return;
    gfx_text_within(s, left, (int)y + 4, text, 1, 0xf1f5f6, (unsigned)(right - left));
}

void desktop_wifi_network_status(const char *address) {
    char next[16] = {0};
    unsigned n = 0;
    if (address)
        while (n < sizeof(next) - 1 &&
               ((address[n] >= '0' && address[n] <= '9') || address[n] == '.')) {
            next[n] = address[n];
            ++n;
        }
    if (address && address[n]) next[0] = 0;
    if (strcmp(next, ip_address)) {
        memcpy(ip_address, next, sizeof(next));
        if (visible) redraw_status();
    }
}

/* Small text above Previous and Next, which the cards end a gap above: the
 * page, and that the scan list overflowed. */
static void paging_notes(struct framebuffer *s, unsigned page_number, unsigned pages, bool truncated) {
    char text[64], *o = text;
    if (pages > 1) {
        o = decimal(stpcpy(o, "PAGE "), page_number);
        o = decimal(stpcpy(o, " OF "), pages);
        if (truncated) o = stpcpy(o, " / ");
    }
    *o = 0;
    if (truncated) strcpy(o, "SOME NETWORKS COULD NOT BE LISTED");
    gfx_text(s, DESKTOP_MARGIN, NOTE_Y, text, 1, 0xb9c9d0);
}

void desktop_wifi_render(struct framebuffer *s) {
    if (!visible) return;
    const struct wifi_setup_view *v = wifi_setup_view();
    unsigned w = screen_w();
    gfx_rect(s, 0, SURFACE_TOP, w, USER_SURFACE_HEIGHT, 0x17232c);
    if (!detail) {
        gfx_text(s, DESKTOP_MARGIN, TITLE_Y, "WI-FI", 2, 0xf1f5f6);
        const char *remote = remote_desktop_password();
        if (!remote[0]) remote = remote_desktop_on() ? "VNC WAIT" : "REMOTE";
        page_host_button(s, remote_x(), HEADER_Y, BUTTON_WIDTH, remote, false);
        page_host_button(s, right_x(), HEADER_Y, RIGHT_WIDTH, "SCAN NETWORKS", false);
        if (v->has_saved) card(s, DESKTOP_MARGIN, SAVED_Y, w - 2 * DESKTOP_MARGIN, &v->saved, true);
        /* Saving a profile takes its network out of the list, which can end
         * the last page: show the new last one. */
        unsigned count = listed_count(v), cols = page_host_card_columns(), cw = page_host_card_width(),
                 grid = v->has_saved ? SAVED_Y + CARD_PITCH : SAVED_Y,
                 per_page = cols * ((NOTE_Y - grid) / CARD_PITCH);
        if (page && page * per_page >= count) page = count ? (count - 1) / per_page : 0;
        drawn = (struct drawn_screen){.valid = true,
                                      .saved = v->has_saved,
                                      .saved_network = saved_row(v),
                                      .previous = page != 0,
                                      .next = (page + 1) * per_page < count,
                                      .grid_y = grid,
                                      .per_page = per_page};
        for (unsigned i = 0; i < per_page && page * per_page + i < count; ++i) {
            const struct wifi_network *network = listed_network(v, page * per_page + i);
            card(s, page_host_card_x(i % cols), grid + (i / cols) * CARD_PITCH, cw, network, false);
            drawn.card[drawn.cards++] = *network;
        }
        /* The status says "Scanning..."; only a finished scan's empty result shows here. */
        if (no_networks(v))
            gfx_text(s, DESKTOP_MARGIN, (int)grid + 4,
                     v->has_saved && v->radio.count ? "NO OTHER NETWORKS FOUND"
                                                    : "NO NETWORKS FOUND",
                     1, 0xb9c9d0);
        if (drawn.previous)
            page_host_button(s, DESKTOP_MARGIN, PAGING_Y, pair_width(), "PREVIOUS", false);
        if (drawn.next) page_host_button(s, pair_second_x(), PAGING_Y, pair_width(), "NEXT", false);
        paging_notes(s, page + 1, count ? (count + per_page - 1) / per_page : 1, v->radio.scan_truncated);
    } else {
        /* The name, escaped: at the title's size where it fits on one line,
         * else smaller on up to two. */
        char name[129];
        name_text(name, sizeof(name), &selected);
        unsigned n = (unsigned)strlen(name), room = status_width(), x = DESKTOP_MARGIN;
        if (n * 12 <= room) gfx_text(s, (int)x, TITLE_Y, name, 2, 0xf1f5f6);
        else {
            gfx_text_within(s, (int)x, TITLE_Y - 2, name, 1, 0xf1f5f6, room);
            if (n > room / 6)
                gfx_text_within(s, (int)x, TITLE_Y + 8, name + room / 6, 1, 0xf1f5f6, room);
        }
        if (both_modes()) {
            page_host_button(s, right_x(), HEADER_Y, BUTTON_WIDTH, "WPA2",
                             security == WIFI_WPA2_PSK);
            page_host_button(s, right_x() + BUTTON_PITCH, HEADER_Y, BUTTON_WIDTH, "WPA3",
                             security == WIFI_WPA3_SAE);
        } else {
            const char *label = mode_label(selected.modes);
            gfx_text(s, (int)(w - DESKTOP_MARGIN - (unsigned)gfx_text_width(label, 1)), TITLE_Y + 4,
                     label, 1, 0xb9c9d0);
        }
        drawn = (struct drawn_screen){.valid = true, .detail = true, .forget = saved_credential(),
                                      .edit_password = key_only()};
        if (security != WIFI_OPEN) {
            gfx_text(s, DESKTOP_MARGIN, LABEL_Y, "PASSWORD", 1, 0xb9c9d0);
            render_password(s, DESKTOP_MARGIN, FIELD_Y);
            page_host_button(s, show_x(), FIELD_Y, BUTTON_WIDTH,
                             drawn.edit_password ? "EDIT" : reveal ? "HIDE" : "SHOW", false);
        } else
            gfx_text(s, DESKTOP_MARGIN, FIELD_Y + (CONTROL_HEIGHT - 7) / 2,
                     "OPEN NETWORK / NO PASSWORD", 1, 0xb9c9d0);
        page_host_button(s, DESKTOP_MARGIN, ACTION_Y, pair_width(),
                         drawn.forget ? "FORGET" : "CONNECT", false);
        page_host_button(s, pair_second_x(), ACTION_Y, pair_width(), "BACK", false);
    }
    render_status(s, DESKTOP_MARGIN, STATUS_Y);
}
