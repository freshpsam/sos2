#ifndef SOS2_SCREEN_KEYBOARD_H
#define SOS2_SCREEN_KEYBOARD_H
#include "graphics.h"
#include "touch.h"
#include "user_abi.h"

/* What a key types, or one of its own actions. */
enum { SCREEN_SHIFT = 1, SCREEN_SYMBOLS, SCREEN_HIDE, SCREEN_PASTE };
enum { SCREEN_PASTE_ID = 34 };

struct screen_key {
    int id, x, y, w, h;
    char text;
};

/* emit gets each key's event, and the character it types on its press. */
struct screen_keyboard {
    uint32_t width;
    void (*emit)(const struct user_event *, char text);
    bool visible, symbols, shift, down, gesture, paste_available;
    int pressed; /* the key's id, or -1 */
    char text;   /* what that key types */
    uint64_t repeat_at;
};

uint32_t screen_keyboard_top(void);
bool screen_keyboard_key(const struct screen_keyboard *, unsigned id, struct screen_key *);
/* Lets go of the key that is down; a held Backspace's release goes out. */
void screen_keyboard_cancel(struct screen_keyboard *);
void screen_keyboard_show(struct screen_keyboard *, bool visible);
/* Observe every pointer report, including outside/hidden keyboard reports, so
 * dragging into the keyboard cannot become a new key press. A consumed gesture
 * remains consumed until release, even if it leaves the keyboard or hides it. */
bool screen_keyboard_handle(struct screen_keyboard *, const struct pointer_event *, uint64_t now);
void screen_keyboard_tick(struct screen_keyboard *, uint64_t now);
/* The keyboard, or one of its keys (screen_keyboard_key), drawn in the
 * desktop's coordinates. */
void screen_keyboard_render(const struct screen_keyboard *, struct framebuffer *);
void screen_keyboard_render_key(const struct screen_keyboard *, struct framebuffer *,
                                const struct screen_key *);
#endif
