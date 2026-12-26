#include "keyboard.h"
#include "platform.h"
#include "sos2/us_keys.h"

enum { QUEUE = 64, REPEAT_AFTER_US = 450000, REPEAT_US = 40000 };

static struct {
    uint8_t code;
    bool down;
} queue[QUEUE];
static unsigned head, tail;
static bool reset;

static struct {
    bool pressed[256], caps;
    unsigned repeat_key;
    uint64_t repeat_at;
} keys;

void keyboard_reset(void) { reset = true; }

void keyboard_key(uint8_t code, bool down) {
    if (!code) return;
    if ((tail + 1) % QUEUE == head) {
        reset = true; /* lost: every key released */
        return;
    }
    queue[tail].code = code;
    queue[tail].down = down;
    tail = (tail + 1) % QUEUE;
}

bool key_is_modifier(unsigned code) {
    return code == 42 || code == 54 || code == 29 || code == 97 || code == 56 || code == 100 ||
           code == 125 || code == 126;
}

unsigned key_modifiers(const bool held[256]) {
    return (held[42] || held[54] ? USER_KEY_SHIFT : 0) |
           (held[29] || held[97] ? USER_KEY_CTRL : 0) | (held[56] || held[100] ? USER_KEY_ALT : 0) |
           (held[125] || held[126] ? USER_KEY_META : 0);
}

unsigned key_of(char text, int *shift) {
    for (unsigned code = 1; code <= 57; ++code)
        for (*shift = 0; *shift < 2; ++*shift)
            if (us_key_text(code, *shift ? USER_KEY_SHIFT : 0) == text) return code;
    return 0;
}

bool key_paste(const struct user_event *event) {
    return event->code == 47 && (event->modifiers & USER_KEY_CTRL) &&
           !(event->modifiers & (USER_KEY_ALT | USER_KEY_META));
}

/* Not the modifiers, nor Caps, Num and Scroll Lock. */
static bool repeatable(unsigned code) {
    return !key_is_modifier(code) && code != 58 && code != 69 && code != 70;
}

static bool transition(struct user_event *event, unsigned code, bool down) {
    bool was = keys.pressed[code], repeat = down && was;
    if ((!down && !was) || (repeat && !repeatable(code))) return false;
    keys.pressed[code] = down;
    if (code == 58 && down && !was) keys.caps = !keys.caps;
    if (down && repeatable(code)) {
        keys.repeat_key = code;
        keys.repeat_at = time_us() + (repeat ? REPEAT_US : REPEAT_AFTER_US);
    } else if (!down && keys.repeat_key == code) keys.repeat_key = 0;
    *event = (struct user_event){.type = USER_EVENT_KEY,
                                 .flags = (down ? USER_EVENT_DOWN : 0) |
                                          (repeat ? USER_EVENT_REPEAT : 0),
                                 .modifiers = key_modifiers(keys.pressed) |
                                              (keys.caps ? USER_KEY_CAPS_LOCK : 0),
                                 .code = code};
    return true;
}

bool keyboard_poll(struct user_event *event) {
    if (reset) {
        reset = false;
        head = tail = 0;
        memset(&keys, 0, sizeof(keys));
        *event = (struct user_event){.type = USER_EVENT_RESET};
        return true;
    }
    while (head != tail) {
        unsigned at = head;
        head = (head + 1) % QUEUE;
        if (transition(event, queue[at].code, queue[at].down)) return true;
    }
    return keys.repeat_key && time_us() >= keys.repeat_at &&
           transition(event, keys.repeat_key, true);
}
