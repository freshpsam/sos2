/* Parse src/app.json before compiling either a C or a Rabbit2 project. */
#include <string.h>
#include "app.h"

static bool take(const char **p, char c) {
    while (**p && strchr(" \t\r\n", **p)) ++*p;
    if (**p != c) return false;
    ++*p;
    return true;
}

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool string_field(const char **p, char *out, size_t capacity) {
    if (!take(p, '"')) return false;
    while (**p != '"') {
        char c = **p;
        if (c < ' ' || c > '~' || capacity <= 1) return false;
        ++*p;
        if (c == '\\') {
            c = *(*p)++;
            if (c == 'u') {
                int value = 0;
                for (unsigned i = 0; i < 4; ++i) {
                    int digit = hex_digit(*(*p)++);
                    if (digit < 0) return false;
                    value = 16 * value + digit;
                }
                if (value < ' ' || value > '~') return false;
                c = (char)value;
            } else if (c != '"' && c != '\\' && c != '/') return false;
        }
        *out++ = c;
        --capacity;
    }
    *out = 0;
    ++*p;
    return true;
}

/* A zero table entry means undefined, except for the transparent dot.
 * An opaque black cell, like every other color, has its alpha byte set. */
static bool colors(const char **p, uint32_t *palette) {
    if (!take(p, '{')) return false;
    if (take(p, '}')) return true;
    do {
        char key[2], rgb[7];
        if (!string_field(p, key, sizeof(key)) || !*key || *key == '.' || !take(p, ':') ||
            !string_field(p, rgb, sizeof(rgb)) || strlen(rgb) != 6) return false;
        unsigned symbol = (unsigned char)*key;
        if (palette[symbol]) return false;
        uint32_t color = 0;
        for (unsigned i = 0; i < 6; ++i) {
            int digit = hex_digit(rgb[i]);
            if (digit < 0) return false;
            color = 16 * color + digit;
        }
        palette[symbol] = 0xff000000 | color;
    } while (take(p, ','));
    return take(p, '}');
}

static bool picture(const char **p, uint32_t *pixels) {
    /* Rows and colors may come in either order. */
    char rows[APP_ICON_SIZE][APP_ICON_SIZE + 1];
    uint32_t palette[128] = {0};
    bool have_colors = false;
    unsigned side = 0;
    do {
        char key[7];
        if (!string_field(p, key, sizeof(key)) || !take(p, ':')) return false;
        if (!strcmp(key, "colors")) {
            if (have_colors || !colors(p, palette)) return false;
            have_colors = true;
        } else if (!strcmp(key, "rows")) {
            if (side || !take(p, '[')) return false;
            do {
                if (side == APP_ICON_SIZE || !string_field(p, rows[side], sizeof(rows[side])))
                    return false;
                ++side;
            } while (take(p, ','));
            if (!take(p, ']')) return false;
        } else return false;
    } while (take(p, ','));
    if (!take(p, '}') || !have_colors || !side || APP_ICON_SIZE % side) return false;

    unsigned scale = APP_ICON_SIZE / side;
    for (unsigned y = 0; y < side; ++y) {
        if (strlen(rows[y]) != side) return false;
        uint32_t *line = pixels + y * scale * APP_ICON_SIZE;
        for (unsigned x = 0; x < side; ++x) {
            unsigned symbol = (unsigned char)rows[y][x];
            uint32_t color = palette[symbol];
            if (!color && symbol != '.') return false;
            for (unsigned i = 0; i < scale; ++i) line[x * scale + i] = color;
        }
        for (unsigned i = 1; i < scale; ++i)
            memcpy(line + i * APP_ICON_SIZE, line, APP_ICON_SIZE * sizeof(*line));
    }
    return true;
}

bool app_manifest_parse(const char *text, struct app_launcher *launcher) {
    struct app_launcher parsed = {0};
    const char *p = text;
    bool have_name = false, have_icon = false, have_libraries = false;
    if (!take(&p, '{')) return false;
    do {
        char key[10];
        if (!string_field(&p, key, sizeof(key)) || !take(&p, ':')) return false;
        if (!strcmp(key, "name")) {
            if (have_name || !string_field(&p, parsed.name, sizeof(parsed.name)) ||
                !*parsed.name) return false;
            bool visible = false;
            for (const char *c = parsed.name; *c; ++c)
                if (*c > ' ') visible = true;
            if (!visible) return false;
            have_name = true;
        } else if (!strcmp(key, "icon")) {
            if (have_icon) return false;
            if (take(&p, '{')) {
                if (!picture(&p, parsed.pixels)) return false;
                parsed.icon = 0;
            } else {
                char glyph[2];
                if (!string_field(&p, glyph, sizeof(glyph)) || *glyph < '!') return false;
                parsed.icon = *glyph;
            }
            have_icon = true;
        } else if (!strcmp(key, "libraries")) {
            /* Earlier Rabbit2 manifests explicitly requested the terminal.
             * Both Shell runtimes already include it. */
            if (have_libraries || !take(&p, '[')) return false;
            if (!take(&p, ']')) {
                char lib[9];
                if (!string_field(&p, lib, sizeof(lib)) || strcmp(lib, "terminal") ||
                    !take(&p, ']')) return false;
            }
            have_libraries = true;
        } else return false;
    } while (take(&p, ','));
    if (!have_name || !have_icon || !take(&p, '}') || !take(&p, 0)) return false;
    *launcher = parsed;
    return true;
}
