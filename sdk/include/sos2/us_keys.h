#ifndef SOS2_US_KEYS_H
#define SOS2_US_KEYS_H
#include <user_abi.h>

/* The character a USER_EVENT_KEY's code types on the US layout, or 0. Shift
 * picks a key's upper character, and Caps Lock shifts letters alone. The number
 * pad types its digits, whatever Num Lock says. Ctrl, Alt and Meta are the
 * caller's to look at. The kernel, the terminal and the programs share this. */
static inline char us_key_text(unsigned code, unsigned modifiers) {
    static const struct {
        unsigned char first, count; /* the row's first key, and how many it has */
        const char *plain, *shifted;
    } rows[] = {
        {2, 12, "1234567890-=", "!@#$%^&*()_+"},
        {16, 12, "qwertyuiop[]", "QWERTYUIOP{}"},
        {30, 12, "asdfghjkl;'`", "ASDFGHJKL:\"~"},
        {43, 11, "\\zxcvbnm,./", "|ZXCVBNM<>?"},
        {55, 1, "*", "*"},
        {57, 1, " ", " "},
        {71, 13, "789-456+1230.", "789-456+1230."},
        {98, 1, "/", "/"},
    };

    for (unsigned i = 0; i < sizeof(rows) / sizeof(*rows); ++i) {
        unsigned index = code - rows[i].first;
        if (code < rows[i].first || index >= rows[i].count) continue;
        char plain = rows[i].plain[index];
        int shift = !!(modifiers & USER_KEY_SHIFT);
        if (plain >= 'a' && plain <= 'z' && (modifiers & USER_KEY_CAPS_LOCK)) shift = !shift;
        return shift ? rows[i].shifted[index] : plain;
    }
    return 0;
}
#endif
