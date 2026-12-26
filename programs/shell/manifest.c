/* Reads src/app.json, of a C or a Rabbit2 project, with Rabbit2's JSON codec. */
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include "app.h"
#include "rabbit2/internal.h"

/* A value's text of 1 to most printable ASCII characters, or NULL. */
static const char *text_of(r2_val value, unsigned most) {
    if (value.type != R2_STR) return NULL;
    const r2_str *s = (const r2_str *)value.obj;
    if (!s->len || s->len > most) return NULL;
    for (unsigned i = 0; i < s->len; ++i)
        if (!isprint((unsigned char)s->data[i])) return NULL;
    return s->data;
}

/* The two fields of an object that has no others. */
static bool fields(r2_val object, const char *const names[2], r2_val values[2]) {
    const r2_map *map = (const r2_map *)object.obj;
    return object.type == R2_MAP && map->count == 2 &&
           r2_map_get_cstr(map, names[0], &values[0]) && r2_map_get_cstr(map, names[1], &values[1]);
}

/* A zero table entry means undefined, except for the transparent dot.
 * An opaque black cell, like every other color, has its alpha byte set. */
static bool colors(r2_val value, uint32_t palette[128]) {
    if (value.type != R2_MAP) return false;
    const r2_map *map = (const r2_map *)value.obj;
    for (uint32_t i = 0; i < map->cap; ++i) {
        if (!map->entries[i].key) continue;
        const char *symbol = text_of(R2_VOBJ(R2_STR, map->entries[i].key), 1);
        const char *rgb = text_of(map->entries[i].val, 6);
        if (!symbol || *symbol == '.' || !rgb || strspn(rgb, "0123456789abcdefABCDEF") != 6)
            return false;
        palette[(unsigned char)*symbol] = 0xff000000 | (uint32_t)strtoul(rgb, NULL, 16);
    }
    return true;
}

static bool picture(r2_val icon, uint32_t *pixels) {
    r2_val parts[2];
    uint32_t palette[128] = {0};
    if (!fields(icon, (const char *const[]){"colors", "rows"}, parts) ||
        !colors(parts[0], palette) || parts[1].type != R2_LIST) return false;
    const r2_list *rows = (const r2_list *)parts[1].obj;
    unsigned side = rows->len, scale = side ? APP_ICON_SIZE / side : 0;
    if (!side || APP_ICON_SIZE % side) return false;
    for (unsigned y = 0; y < APP_ICON_SIZE; ++y) {
        const char *row = text_of(rows->items[y / scale], side);
        if (!row || strlen(row) != side) return false;
        for (unsigned x = 0; x < APP_ICON_SIZE; ++x) {
            char symbol = row[x / scale];
            *pixels = palette[(unsigned char)symbol];
            if (!*pixels++ && symbol != '.') return false;
        }
    }
    return true;
}

bool app_manifest_parse(const char *text, struct app_launcher *launcher) {
    struct app_launcher parsed = {0};
    r2_vm *vm = malloc(sizeof(*vm));
    if (!vm) return false;
    r2_vm_init(vm);
    r2_val manifest, parts[2];
    bool valid = r2_json_parse_str(vm, text, strlen(text), &manifest) && !vm->has_error &&
                 fields(manifest, (const char *const[]){"name", "icon"}, parts);
    const char *name = valid ? text_of(parts[0], APP_NAME_MAX) : NULL;
    valid = name && name[strspn(name, " ")];
    if (valid) {
        strcpy(parsed.name, name);
        const char *icon = text_of(parts[1], 1);
        if (icon) parsed.icon = *icon;
        valid = icon ? *icon != ' ' : picture(parts[1], parsed.pixels);
    }
    r2_vm_free(vm);
    free(vm);
    if (valid) *launcher = parsed;
    return valid;
}
