#ifndef SOS2_RABBIT2_KEYS_H
#define SOS2_RABBIT2_KEYS_H
#include <string.h>

/* Shared by Rabbit2 and the Shell agent so a named test key is the
 * same physical key that key_down, key_pressed and key_released use. */
static inline int r2_key_code(const char *s, int *alt_code) {
    if (s[0] && !s[1]) {
        char c = s[0];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        static const char *row1 = "qwertyuiop";
        static const char *row2 = "asdfghjkl";
        static const char *row3 = "zxcvbnm";
        static const char *nums = "1234567890";
        const char *q;
        if ((q = strchr(row1, c))) return 16 + (int)(q - row1);
        if ((q = strchr(row2, c))) return 30 + (int)(q - row2);
        if ((q = strchr(row3, c))) return 44 + (int)(q - row3);
        if ((q = strchr(nums, c))) return 2 + (int)(q - nums);
        if (c == ' ') return 57;
        if (c == '-') return 12;
        if (c == '=') return 13;
        if (c == '[') return 26;
        if (c == ']') return 27;
        if (c == ';') return 39;
        if (c == '\'') return 40;
        if (c == '`') return 41;
        if (c == '\\') return 43;
        if (c == ',') return 51;
        if (c == '.') return 52;
        if (c == '/') return 53;
        return -1;
    }
    if (strcmp(s, "shift") == 0) { if (alt_code) *alt_code = 54; return 42; }
    if (strcmp(s, "ctrl") == 0)  { if (alt_code) *alt_code = 97; return 29; }
    if (strcmp(s, "alt") == 0)   { if (alt_code) *alt_code = 100; return 56; }
    static const struct { const char *name; int code; } names[] = {
        {"esc", 1}, {"escape", 1}, {"backspace", 14}, {"tab", 15},
        {"enter", 28}, {"return", 28}, {"lctrl", 29}, {"rctrl", 97},
        {"lshift", 42}, {"rshift", 54}, {"lalt", 56}, {"ralt", 100}, {"space", 57},
        {"up", 103}, {"down", 108}, {"left", 105}, {"right", 106},
        {"home", 102}, {"end", 107}, {"pgup", 104}, {"pgdn", 109}, {"delete", 111},
        {"f1", 59}, {"f2", 60}, {"f3", 61}, {"f4", 62}, {"f5", 63}, {"f6", 64},
        {"f7", 65}, {"f8", 66}, {"f9", 67}, {"f10", 68}, {"f11", 87}, {"f12", 88},
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (strcmp(s, names[i].name) == 0) return names[i].code;
    }
    return -1;
}
#endif
