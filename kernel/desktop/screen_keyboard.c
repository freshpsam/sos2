#include "screen_keyboard.h"
#include "display.h"
#include "keyboard.h"
#include "platform.h"
#include "sos2/desktop_ui.h"

/* Shared pointer/touch UI: no QEMU or hardware-keyboard dependency. The page
 * viewport stops above this trusted surface; pages cannot draw over its keys. */

/* Keep the top at row 266, leaving 218 rows of the app in view. PASTE
 * and HIDE sit above four rows, all the height of a desktop button. */
enum {
    TOP = 266,
    ROW_PITCH = CONTROL_HEIGHT + DESKTOP_GAP,
    BAR_Y = SCREEN_HEIGHT - 5 * ROW_PITCH,
    KEYS = 33 /* in the rows */
};

/* The rows' keys as what they type: letters, capitals, symbols and more
 * symbols. \1 is SCREEN_SHIFT and \2 SCREEN_SYMBOLS. */
static const char *const layers[] = {
    "qwertyuiop" "asdfghjkl" "\1zxcvbnm\b" "\2, .\n",
    "QWERTYUIOP" "ASDFGHJKL" "\1ZXCVBNM\b" "\2, .\n",
    "1234567890" "-/:;()$&@" "\1!?#^%+|\b" "\2, .\n",
    "[]{}<>\\=_~" "`'\"*+-/:@" "\1!?#^%+|\b" "\2, .\n",
};
static const uint8_t row_start[] = {0, 10, 19, 28, KEYS};

/* Twenty half-key columns allow the staggered rows. Round the boundaries
 * before subtracting the gap so only the keys grow on wide screens. */
static int column_x(const struct screen_keyboard *keyboard, unsigned column) {
    unsigned span = keyboard->width - 2 * DESKTOP_MARGIN + DESKTOP_GAP;
    return DESKTOP_MARGIN + (int)(span * column / 20);
}

static unsigned columns(char text) {
    return text == ' ' ? 8 : text == '\n' ? 5 : text == '\b' || text < SCREEN_HIDE ? 3 : 2;
}

bool screen_keyboard_key(const struct screen_keyboard *keyboard, unsigned id,
                         struct screen_key *key) {
    const char *keys = layers[2 * keyboard->symbols + keyboard->shift];
    *key = (struct screen_key){.id = (int)id, .y = BAR_Y, .w = BUTTON_WIDTH, .h = CONTROL_HEIGHT};
    if (id < KEYS) {
        unsigned row = 0, column = 0;
        while (id >= row_start[row + 1]) ++row;
        if (row == 1) column = 1;
        for (unsigned i = row_start[row]; i < id; ++i) column += columns(keys[i]);
        key->text = keys[id];
        key->x = column_x(keyboard, column);
        key->y += (int)(row + 1) * ROW_PITCH;
        key->w = column_x(keyboard, column + columns(keys[id])) - key->x - DESKTOP_GAP;
        return true;
    }
    if (id != KEYS && id != SCREEN_PASTE_ID) return false;
    key->text = id == KEYS ? SCREEN_HIDE : SCREEN_PASTE;
    key->x = (int)keyboard->width - DESKTOP_MARGIN - (id == KEYS ? BUTTON_WIDTH : WIDE_BUTTON);
    return true;
}

uint32_t screen_keyboard_top(void) { return TOP; }

static bool screen_keyboard_hit(const struct screen_keyboard *keyboard, uint32_t x, uint32_t y,
                                struct screen_key *key) {
    for (unsigned id = 0; screen_keyboard_key(keyboard, id, key); ++id)
        if (x >= (unsigned)key->x && x < (unsigned)(key->x + key->w) && y >= (unsigned)key->y &&
            y < (unsigned)(key->y + key->h))
            return key->text != SCREEN_PASTE || keyboard->paste_available;
    return false;
}

static void emit_key(const struct screen_keyboard *keyboard, char text, unsigned flags) {
    int shift = 0;
    unsigned code = text == '\b'           ? 14
                    : text == '\n'         ? 28
                    : text == SCREEN_PASTE ? 47
                                           : key_of(text, &shift);
    struct user_event event = {.type = USER_EVENT_KEY, .code = code, .flags = flags};
    if (flags & USER_EVENT_DOWN)
        event.modifiers = text == SCREEN_PASTE ? USER_KEY_CTRL : shift ? USER_KEY_SHIFT : 0;
    keyboard->emit(&event, (flags & USER_EVENT_DOWN) && text != SCREEN_PASTE ? text : 0);
}

void screen_keyboard_cancel(struct screen_keyboard *keyboard) {
    bool release = keyboard->pressed >= 0 && keyboard->text == '\b';
    keyboard->pressed = -1;
    /* Keep down/gesture until the real release. Focus/layout changes must not
     * let a still-held finger acquire a second key or a different surface. */
    if (release) emit_key(keyboard, '\b', 0);
}

void screen_keyboard_show(struct screen_keyboard *keyboard, bool visible) {
    if (keyboard->visible == visible) return;
    screen_keyboard_cancel(keyboard);
    keyboard->visible = visible;
}

bool screen_keyboard_handle(struct screen_keyboard *keyboard, const struct pointer_event *event,
                            uint64_t now) {
    bool press = !keyboard->down && event->down && !event->cancelled;
    bool release = keyboard->down && !event->down && !event->cancelled;
    bool owned = keyboard->gesture;
    keyboard->down = event->down && !event->cancelled;
    if (event->cancelled) {
        screen_keyboard_cancel(keyboard);
        keyboard->gesture = false;
        return owned;
    }
    if (!keyboard->down) keyboard->gesture = false;
    if (!keyboard->visible) return owned;
    struct screen_key hit;
    if (keyboard->pressed >= 0) {
        char text = keyboard->text;
        bool same =
            screen_keyboard_hit(keyboard, event->x, event->y, &hit) && hit.id == keyboard->pressed;
        if (!same || release) screen_keyboard_cancel(keyboard);
        if (!same || !release) return true;
        if (text == SCREEN_HIDE) keyboard->visible = false;
        else if (text == SCREEN_SHIFT) keyboard->shift = !keyboard->shift;
        else if (text == SCREEN_SYMBOLS) {
            keyboard->symbols = !keyboard->symbols;
            keyboard->shift = false;
        } else {
            if (!keyboard->symbols && text != SCREEN_PASTE) keyboard->shift = false;
            if (text != '\b') {
                emit_key(keyboard, text, USER_EVENT_DOWN);
                emit_key(keyboard, text, 0);
            }
        }
        return true;
    }
    if (owned) return true;
    if (event->x >= keyboard->width || event->y < TOP || event->y >= SCREEN_HEIGHT) return false;
    if (press) {
        keyboard->gesture = true;
        if (screen_keyboard_hit(keyboard, event->x, event->y, &hit)) {
            keyboard->pressed = hit.id;
            keyboard->text = hit.text;
            if (hit.text == '\b') {
                keyboard->repeat_at = now + 450000;
                emit_key(keyboard, '\b', USER_EVENT_DOWN);
            }
        }
    }
    return true;
}

void screen_keyboard_tick(struct screen_keyboard *keyboard, uint64_t now) {
    if (keyboard->pressed >= 0 && keyboard->text == '\b' && now >= keyboard->repeat_at) {
        keyboard->repeat_at = now + 60000;
        emit_key(keyboard, '\b', USER_EVENT_DOWN | USER_EVENT_REPEAT);
    }
}

void screen_keyboard_render_key(const struct screen_keyboard *keyboard,
                                struct framebuffer *screen, const struct screen_key *key) {
    bool symbols = keyboard->symbols, shift = keyboard->shift;
    bool disabled = key->text == SCREEN_PASTE && !keyboard->paste_available;
    bool accent = key->id == keyboard->pressed || (key->text == SCREEN_SHIFT && shift);
    uint32_t fill = disabled ? DESKTOP_DISABLED : accent ? DESKTOP_ACCENT
                    : key->text == '\n' ? 0x396d67 : DESKTOP_BUTTON;
    char label[8] = {key->text};
    switch (key->text) {
        case SCREEN_SHIFT: strcpy(label, !symbols ? "SHIFT" : shift ? "123" : "#+="); break;
        case SCREEN_SYMBOLS: strcpy(label, symbols ? "ABC" : "?123"); break;
        case SCREEN_HIDE: strcpy(label, "HIDE"); break;
        case SCREEN_PASTE: strcpy(label, "PASTE"); break;
        case '\b': strcpy(label, "DELETE"); break;
        case '\n': strcpy(label, "ENTER"); break;
        case ' ': strcpy(label, "SPACE"); break;
    }
    gfx_rect(screen, key->x, key->y, key->w, key->h, fill);
    desktop_label(screen, key->x, key->y, key->w, key->h, label, DESKTOP_SCALE,
                  disabled ? DESKTOP_MUTED : accent ? DESKTOP_BACKGROUND : DESKTOP_TEXT);
}

void screen_keyboard_render(const struct screen_keyboard *keyboard, struct framebuffer *screen) {
    if (!keyboard->visible) return;
    gfx_rect(screen, 0, TOP, (int)keyboard->width, SCREEN_HEIGHT - TOP, DESKTOP_BAND);
    gfx_rect(screen, 0, TOP, (int)keyboard->width, 2, DESKTOP_ACCENT);
    gfx_text(screen, DESKTOP_MARGIN, BAR_Y + (CONTROL_HEIGHT - DESKTOP_TEXT_HEIGHT) / 2, "KEYBOARD",
             DESKTOP_SCALE, DESKTOP_MUTED);
    struct screen_key key;
    for (unsigned id = 0; screen_keyboard_key(keyboard, id, &key); ++id)
        screen_keyboard_render_key(keyboard, screen, &key);
}
