#include "screen_keyboard.h"
#include "desktop_ui.h"
#include "platform.h"
#include <limits.h>

/* Shared pointer/touch UI: no QEMU or hardware-keyboard dependency. The page
 * viewport stops above this trusted surface; pages cannot draw over its keys. */
static const struct {
    unsigned code;
    char normal, upper;
} symbols_row[] = {
    {12, '-', 0}, {53, '/', 0}, {39, ':', 1}, {39, ';', 0}, {10, '(', 1},
    {11, ')', 1}, {5, '$', 1},  {8, '&', 1},  {3, '@', 1},
};

static const struct {
    unsigned code;
    char text;
    bool shift;
} extra_symbols[] = {
    {26, '[', false}, {27, ']', false},  {26, '{', true},  {27, '}', true}, {51, '<', true},
    {52, '>', true},  {43, '\\', false}, {13, '=', false}, {12, '_', true}, {41, '~', true},
    {41, '`', false}, {40, '\'', false}, {40, '"', true},  {9, '*', true},  {13, '+', true},
    {12, '-', false}, {53, '/', false},  {39, ':', true},  {3, '@', true},
};

/* Keep the top at row 266, leaving 218 rows of the app in view. PASTE
 * and HIDE sit above four rows, all the height of a desktop button. */
enum {
    PLAN = 480,
    PLAN_TOP = 266,
    ROW_PITCH = CONTROL_HEIGHT + DESKTOP_GAP,
    BAR_Y = PLAN - 5 * ROW_PITCH,
    ROW_Y = BAR_Y + ROW_PITCH,
    KEY_V = 47
};

/* Twenty half-key columns allow the staggered rows. Round the boundaries
 * before subtracting the gap so only the keys grow on wide screens. */
static int column_x(const struct screen_keyboard *keyboard, int column) {
    int span = (int)keyboard->width - 2 * DESKTOP_MARGIN + DESKTOP_GAP;
    return DESKTOP_MARGIN + (int)((int64_t)span * column / 20);
}

static int sy(const struct screen_keyboard *keyboard, int y) {
    return (int)((int64_t)y * keyboard->height / PLAN);
}

bool screen_keyboard_key(const struct screen_keyboard *keyboard, unsigned id,
                         struct screen_key *key) {
    bool symbols = keyboard->symbols, shift = keyboard->shift;
    *key = (struct screen_key){.id = (int)id, .action = SCREEN_KEY};
    int start = 0, span = 2;
    if (id < 10) {
        start = 2 * id;
        key->y = ROW_Y;
        key->code = symbols ? id + 2 : id + 16;
        key->label[0] = symbols ? "1234567890"[id] : "qwertyuiop"[id];
    } else if (id < 19) {
        unsigned col = id - 10;
        start = 1 + 2 * col;
        key->y = ROW_Y + ROW_PITCH;
        key->code = symbols ? symbols_row[col].code : 30 + col;
        key->shift = symbols && symbols_row[col].upper;
        key->label[0] = symbols ? symbols_row[col].normal : "asdfghjkl"[col];
    } else if (id < 28) {
        unsigned col = id - 19;
        key->y = ROW_Y + 2 * ROW_PITCH;
        if (!col) {
            span = 3;
            key->action = SCREEN_SHIFT;
            strcpy(key->label, symbols ? (shift ? "123" : "#+=") : "SHIFT");
        } else if (col == 8) {
            start = 17;
            span = 3;
            key->code = 14;
            strcpy(key->label, "DELETE");
        } else {
            start = 3 + 2 * (col - 1);
            static const unsigned codes[] = {2, 53, 4, 7, 6, 13, 43};
            key->code = symbols ? codes[col - 1] : 44 + col - 1;
            key->shift = symbols;
            key->label[0] = symbols ? "!?#^%+|"[col - 1] : "zxcvbnm"[col - 1];
        }
    } else if (id < 33) {
        static const int positions[] = {0, 3, 5, 13, 15, 20};
        unsigned col = id - 28;
        start = positions[col];
        span = positions[col + 1] - start;
        key->y = ROW_Y + 3 * ROW_PITCH;
        if (!col) {
            key->action = SCREEN_SYMBOLS;
            strcpy(key->label, symbols ? "ABC" : "?123");
        } else if (col == 1) {
            key->code = 51;
            strcpy(key->label, ",");
        } else if (col == 2) {
            key->code = 57;
            strcpy(key->label, "SPACE");
        } else if (col == 3) {
            key->code = 52;
            strcpy(key->label, ".");
        } else {
            key->code = 28;
            strcpy(key->label, "ENTER");
        }
    } else if (id == 33 || id == SCREEN_PASTE_ID) {
        bool paste = id == SCREEN_PASTE_ID;
        key->x = (int)keyboard->width - DESKTOP_MARGIN - (paste ? WIDE_BUTTON : BUTTON_WIDTH);
        key->y = BAR_Y;
        key->w = BUTTON_WIDTH;
        key->action = paste ? SCREEN_PASTE : SCREEN_HIDE;
        if (paste) key->code = KEY_V;
        strcpy(key->label, paste ? "PASTE" : "HIDE");
    } else return false;
    if (!key->w) {
        key->x = column_x(keyboard, start);
        key->w = column_x(keyboard, start + span) - key->x - DESKTOP_GAP;
    }
    key->h = sy(keyboard, key->y + CONTROL_HEIGHT) - sy(keyboard, key->y);
    key->y = sy(keyboard, key->y);
    if (symbols && shift && id < 19) {
        key->code = extra_symbols[id].code;
        key->label[0] = extra_symbols[id].text;
        key->shift = extra_symbols[id].shift;
    }
    if (!symbols && key->label[0] >= 'a' && key->label[0] <= 'z') {
        key->shift = shift;
        if (shift) key->label[0] -= 'a' - 'A';
    }
    if (key->action == SCREEN_KEY) {
        if (!key->label[1]) key->text = key->label[0];
        else if (key->code == 57) key->text = ' ';
        else if (key->code == 14) key->text = '\b';
        else if (key->code == 28) key->text = '\n';
    }
    return true;
}

void screen_keyboard_init(struct screen_keyboard *keyboard, uint32_t width, uint32_t height) {
    *keyboard = (struct screen_keyboard){.pressed = -1};
    if (width > INT_MAX || height > INT_MAX) return;
    keyboard->width = width;
    keyboard->height = height;
}

uint32_t screen_keyboard_top(const struct screen_keyboard *keyboard) {
    return (uint32_t)sy(keyboard, PLAN_TOP);
}

static bool screen_keyboard_hit(const struct screen_keyboard *keyboard, uint32_t x, uint32_t y,
                                struct screen_key *key) {
    if (x >= keyboard->width || y >= keyboard->height) return false;
    for (unsigned id = 0; screen_keyboard_key(keyboard, id, key); ++id)
        if (x >= (unsigned)key->x && x < (unsigned)(key->x + key->w) && y >= (unsigned)key->y &&
            y < (unsigned)(key->y + key->h))
            return key->action != SCREEN_PASTE || keyboard->paste_available;
    return false;
}

static void emit_key(const struct screen_key *key, unsigned flags, screen_keyboard_emit emit,
                     void *context) {
    if (!emit) return;
    struct user_event event = {.type = USER_EVENT_KEY, .code = key->code, .flags = flags};
    if (flags & USER_EVENT_DOWN) {
        if (key->action == SCREEN_PASTE) event.modifiers = USER_KEY_CTRL;
        else if (key->shift) event.modifiers = USER_KEY_SHIFT;
    }
    emit(context, &event, flags & USER_EVENT_DOWN ? key->text : 0);
}

void screen_keyboard_cancel(struct screen_keyboard *keyboard, screen_keyboard_emit emit,
                            void *context) {
    bool release = keyboard->backspace;
    struct screen_key key = keyboard->key;
    keyboard->pressed = -1;
    keyboard->backspace = false;
    /* Keep down/gesture until the real release. Focus/layout changes must not
     * let a still-held finger acquire a second key or a different surface. */
    if (release) emit_key(&key, 0, emit, context);
}

void screen_keyboard_show(struct screen_keyboard *keyboard, bool visible, screen_keyboard_emit emit,
                          void *context) {
    if (keyboard->visible == visible) return;
    screen_keyboard_cancel(keyboard, emit, context);
    keyboard->visible = visible && keyboard->width && keyboard->height;
}

bool screen_keyboard_handle(struct screen_keyboard *keyboard, const struct pointer_event *event,
                            uint64_t now, screen_keyboard_emit emit, void *context) {
    bool press = !keyboard->down && event->down && !event->cancelled;
    bool release = keyboard->down && !event->down && !event->cancelled;
    bool owned = keyboard->gesture;
    keyboard->down = event->down && !event->cancelled;
    if (event->cancelled) {
        screen_keyboard_cancel(keyboard, emit, context);
        keyboard->gesture = false;
        return owned;
    }
    if (!keyboard->down) keyboard->gesture = false;
    if (!keyboard->visible) return owned;
    if (keyboard->pressed >= 0) {
        struct screen_key hit;
        bool same =
            screen_keyboard_hit(keyboard, event->x, event->y, &hit) && hit.id == keyboard->pressed;
        if (!same) screen_keyboard_cancel(keyboard, emit, context);
        else if (release) {
            struct screen_key key = keyboard->key;
            bool backspace = keyboard->backspace;
            screen_keyboard_cancel(keyboard, emit, context);
            if (key.action == SCREEN_HIDE) keyboard->visible = false;
            else if (key.action == SCREEN_SHIFT) keyboard->shift = !keyboard->shift;
            else if (key.action == SCREEN_SYMBOLS) {
                keyboard->symbols = !keyboard->symbols;
                keyboard->shift = false;
            } else {
                if (!keyboard->symbols && key.action != SCREEN_PASTE) keyboard->shift = false;
                if (!backspace) {
                    emit_key(&key, USER_EVENT_DOWN, emit, context);
                    emit_key(&key, 0, emit, context);
                }
            }
        }
        return true;
    }
    if (owned) return true;
    if (event->x >= keyboard->width || event->y < screen_keyboard_top(keyboard) ||
        event->y >= keyboard->height)
        return false;
    if (press) {
        keyboard->gesture = true;
        if (screen_keyboard_hit(keyboard, event->x, event->y, &keyboard->key)) {
            keyboard->pressed = keyboard->key.id;
            if (keyboard->key.code == 14) {
                keyboard->backspace = true;
                keyboard->repeat_at = now + 450000;
                emit_key(&keyboard->key, USER_EVENT_DOWN, emit, context);
            }
        }
    }
    return true;
}

void screen_keyboard_tick(struct screen_keyboard *keyboard, uint64_t now, screen_keyboard_emit emit,
                          void *context) {
    if (keyboard->visible && keyboard->backspace && now >= keyboard->repeat_at) {
        keyboard->repeat_at = now + 60000;
        emit_key(&keyboard->key, USER_EVENT_DOWN | USER_EVENT_REPEAT, emit, context);
    }
}

void screen_keyboard_render_key(const struct screen_keyboard *keyboard,
                                struct framebuffer *screen, const struct screen_key *key) {
    bool disabled = key->action == SCREEN_PASTE && !keyboard->paste_available;
    bool accent = key->id == keyboard->pressed || (key->action == SCREEN_SHIFT && keyboard->shift);
    uint32_t fill = disabled ? DESKTOP_DISABLED : accent ? DESKTOP_ACCENT
                    : key->code == 28 ? 0x396d67 : DESKTOP_BUTTON;
    gfx_rect(screen, key->x, key->y, key->w, key->h, fill);
    desktop_label(screen, key->x, key->y, key->w, key->h, key->label, DESKTOP_SCALE,
                  disabled ? DESKTOP_MUTED : accent ? DESKTOP_BACKGROUND : DESKTOP_TEXT);
}

void screen_keyboard_render(const struct screen_keyboard *keyboard, struct framebuffer *screen) {
    if (!keyboard->visible) return;
    int top = (int)screen_keyboard_top(keyboard);
    gfx_rect(screen, 0, top, (int)keyboard->width, (int)keyboard->height - top, DESKTOP_BAND);
    gfx_rect(screen, 0, top, (int)keyboard->width, 2, DESKTOP_ACCENT);
    int label_y = sy(keyboard, BAR_Y + (CONTROL_HEIGHT - DESKTOP_TEXT_HEIGHT) / 2);
    gfx_text(screen, DESKTOP_MARGIN, label_y, "KEYBOARD", DESKTOP_SCALE, DESKTOP_MUTED);
    struct screen_key key;
    for (unsigned id = 0; screen_keyboard_key(keyboard, id, &key); ++id)
        screen_keyboard_render_key(keyboard, screen, &key);
}

bool screen_keyboard_paste(const struct user_event *event) {
    return event->code == KEY_V && (event->modifiers & USER_KEY_CTRL) &&
           !(event->modifiers & (USER_KEY_ALT | USER_KEY_META));
}

char screen_keyboard_text(const struct user_event *event) {
    if (event->modifiers & (USER_KEY_CTRL | USER_KEY_ALT | USER_KEY_META)) return 0;
    unsigned code = event->code;
    bool shift = event->modifiers & USER_KEY_SHIFT;
    char c = 0;
    if (code >= 16 && code <= 25) c = "qwertyuiop"[code - 16];
    else if (code >= 30 && code <= 38) c = "asdfghjkl"[code - 30];
    else if (code >= 44 && code <= 50) c = "zxcvbnm"[code - 44];
    if (c) return shift != !!(event->modifiers & USER_KEY_CAPS_LOCK) ? c - 'a' + 'A' : c;
    if (code >= 2 && code <= 11) return (shift ? "!@#$%^&*()" : "1234567890")[code - 2];
    const unsigned codes[] = {12, 13, 26, 27, 39, 40, 41, 43, 51, 52, 53, 57};
    const char *plain = "-=[];'`\\,./ ", *upper = "_+{}:\"~|<>? ";
    for (unsigned i = 0; i < sizeof(codes) / sizeof(*codes); ++i)
        if (code == codes[i]) return (shift ? upper : plain)[i];
    return 0;
}
