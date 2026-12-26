/* JSON for scripts, for models (model.c) and for Shell's coding agent. */
#include "internal.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Reading ---- */

typedef struct {
    r2_vm *vm;
    const char *at, *end;
    int depth;
} json_t;

int r2_hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    c |= 0x20;
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

static void skip_blanks(json_t *in) {
    while (in->at < in->end && (*in->at == ' ' || *in->at == '\n' || *in->at == '\r' ||
                                *in->at == '\t')) in->at++;
}

/* Past this character if it comes next. */
static bool eat(json_t *in, char c) {
    skip_blanks(in);
    if (in->at == in->end || *in->at != c) return false;
    in->at++;
    return true;
}

static bool eat_word(json_t *in, const char *word) {
    const char *at = in->at;
    for (; *word; word++) {
        if (at == in->end || *at++ != *word) return false;
    }
    in->at = at;
    return true;
}

static bool eat_digits(json_t *in) {
    const char *start = in->at;
    while (in->at < in->end && *in->at >= '0' && *in->at <= '9') in->at++;
    return in->at > start;
}

/* The four digits after \u, or -1. */
static int32_t code_unit(json_t *in) {
    int32_t unit = 0;
    for (int i = 0; i < 4; i++) {
        int digit = in->at < in->end ? r2_hex_digit(*in->at++) : -1;
        if (digit < 0) return -1;
        unit = unit << 4 | digit;
    }
    return unit;
}

/* A character after \u, in UTF-8. Two escapes are the halves of one above
 * 0xffff. Returns the end of it, or NULL. */
static char *read_unicode(json_t *in, char *to) {
    int32_t c = code_unit(in);
    if (c >= 0xD800 && c <= 0xDFFF) {
        int32_t low = c < 0xDC00 && eat_word(in, "\\u") ? code_unit(in) : -1;
        if (low < 0xDC00 || low > 0xDFFF) return NULL;
        c = 0x10000 + ((c - 0xD800) << 10) + low - 0xDC00;
    }
    if (c < 0) return NULL;
    int more = c < 0x80 ? 0 : c < 0x800 ? 1 : c < 0x10000 ? 2 : 3; /* bytes after the first */
    *to++ = (char)(more ? 0xFF00 >> (more + 1) | c >> (6 * more) : c);
    while (more--) *to++ = (char)(0x80 | (c >> (6 * more) & 0x3F));
    return to;
}

/* The rest of a string after its quote. It is never longer than it is written. */
static bool read_string(json_t *in, r2_val *out) {
    static const char names[] = "\"\\/bfnrt", values[] = "\"\\/\b\f\n\r\t";
    const char *end = in->at;
    while (end < in->end && *end != '"') end += *end == '\\' ? 2 : 1;
    if (end >= in->end) return false;
    char *text = (char *)malloc((size_t)(end - in->at) + 1), *to = text;
    while (to && in->at < end) {
        char c = *in->at++;
        const char *name = NULL;
        if (c == '\\') name = (const char *)memchr(names, *in->at, sizeof(names) - 1);
        if (name) {
            in->at++;
            *to++ = values[name - names];
        } else if (c == '\\') {
            to = eat_word(in, "u") ? read_unicode(in, to) : NULL;
        } else if ((unsigned char)c < 0x20) {
            to = NULL;
        } else {
            *to++ = c;
        }
    }
    in->at = end + 1;
    if (to) *out = r2_str_val(r2_str_new(in->vm, text, (uint32_t)(to - text)));
    free(text);
    return to && !in->vm->has_error;
}

static bool read_number(json_t *in, r2_val *out) {
    const char *start = in->at;
    char text[128];
    eat_word(in, "-");
    if (!eat_word(in, "0") && !eat_digits(in)) return false;
    bool whole = true;
    if (eat_word(in, ".")) {
        whole = false;
        if (!eat_digits(in)) return false;
    }
    if (eat_word(in, "e") || eat_word(in, "E")) {
        whole = false;
        if (!eat_word(in, "+")) eat_word(in, "-");
        if (!eat_digits(in)) return false;
    }
    size_t len = (size_t)(in->at - start);
    if (len >= sizeof(text)) return false;
    memcpy(text, start, len);
    text[len] = 0;
    long long i = whole ? strtoll(text, NULL, 10) : INT64_MAX;
    *out = i == (int32_t)i ? R2_VINT(i) : R2_VFLT(strtof(text, NULL));
    return true;
}

static bool read_value(json_t *in, r2_val *out);

/* The items of a list or map after its bracket. */
static bool read_items(json_t *in, char close, r2_val *out) {
    r2_vm *vm = in->vm;
    bool map = close == '}';
    *out = map ? R2_VOBJ(R2_MAP, r2_map_new(vm)) : R2_VOBJ(R2_LIST, r2_list_new(vm, 4));
    if (vm->has_error) return false;
    if (eat(in, close)) return true;
    do {
        r2_val key = R2_VNIL(), item;
        if (map && !(eat(in, '"') && read_string(in, &key) && eat(in, ':'))) return false;
        if (!read_value(in, &item)) return false;
        if (map) r2_map_set(vm, (r2_map *)out->obj, (r2_str *)key.obj, item);
        else r2_list_push(vm, (r2_list *)out->obj, item);
    } while (!vm->has_error && eat(in, ','));
    return !vm->has_error && eat(in, close);
}

static bool read_value(json_t *in, r2_val *out) {
    if (in->depth >= 64) return false;
    in->depth++;
    skip_blanks(in);
    bool ok;
    char first = in->at < in->end ? *in->at : 0;
    if (first == '"' || first == '[' || first == '{') in->at++;
    switch (first) {
        case '"': ok = read_string(in, out); break;
        case '[': ok = read_items(in, ']', out); break;
        case '{': ok = read_items(in, '}', out); break;
        case 't': ok = eat_word(in, "true"); *out = R2_VBOOL(1); break;
        case 'f': ok = eat_word(in, "false"); *out = R2_VBOOL(0); break;
        case 'n': ok = eat_word(in, "null"); *out = R2_VNIL(); break;
        default:  ok = read_number(in, out); break;
    }
    in->depth--;
    return ok;
}

bool r2_json_parse_str(r2_vm *vm, const char *src, size_t len, r2_val *out) {
    json_t in = {vm, src, src + len, 0};
    if (!read_value(&in, out)) return false;
    skip_blanks(&in);
    return in.at == in.end;
}

/* ---- Writing ---- */

static void put(r2_buf *b, const char *text) {
    r2_buf_put(b, text, strlen(text));
}

static void put_char(r2_buf *b, char c) {
    r2_buf_put(b, &c, 1);
}

static void put_string(r2_buf *b, const r2_str *s) {
    static const char values[] = "\n\r\t\"\\", names[] = "nrt\"\\";
    const char *at = s->data, *end = at + s->len;
    put_char(b, '"');
    while (at < end) {
        const char *plain = at;
        while (at < end && (unsigned char)*at >= 0x20 && *at != '"' && *at != '\\') at++;
        r2_buf_put(b, plain, (size_t)(at - plain));
        if (at == end) break;
        char text[8];
        const char *value = (const char *)memchr(values, *at, sizeof(values) - 1);
        if (value) sprintf(text, "\\%c", names[value - values]);
        else sprintf(text, "\\u%04x", (unsigned)*at);
        put(b, text);
        at++;
    }
    put_char(b, '"');
}

static void put_float(r2_buf *b, float f) {
    char text[32];
    if (!isfinite(f)) {
        put(b, "null");
        return;
    }
    /* Keep short decimals when possible. Nine significant digits suffice to
     * recover any binary32, and a decimal point or exponent keeps the parser
     * from producing an int. */
    snprintf(text, sizeof(text), "%.7g", (double)f);
    if (strtof(text, NULL) != f) snprintf(text, sizeof(text), "%.9g", (double)f);
    put(b, text);
    if (!strpbrk(text, ".e")) put(b, ".0");
}

/* An error ends the walk at once: a list or map within itself twice has more
 * ways down than can ever be tried. */
static void put_value(r2_buf *b, r2_val v, int depth) {
    const r2_list *l = v.type == R2_LIST ? (const r2_list *)v.obj : NULL;
    const r2_map *m = v.type == R2_MAP ? (const r2_map *)v.obj : NULL;
    uint32_t dim = (uint32_t)r2_vec_dim(v.type);
    char text[16];
    if (depth > 32) b->failed = true;
    if (b->failed) return;
    if (v.type == R2_BOOL) {
        put(b, v.i ? "true" : "false");
    } else if (v.type == R2_INT) {
        sprintf(text, "%d", (int)v.i);
        put(b, text);
    } else if (v.type == R2_FLOAT) {
        put_float(b, v.f);
    } else if (v.type == R2_STR) {
        put_string(b, (const r2_str *)v.obj);
    } else if (l || m || dim) {
        bool more = false;
        put_char(b, m ? '{' : '[');
        for (uint32_t i = 0; i < (m ? m->cap : l ? l->len : dim) && !b->failed; i++) {
            if (m && !r2_map_live(&m->entries[i])) continue;
            if (more) put_char(b, ',');
            more = true;
            if (m) {
                put_string(b, m->entries[i].key);
                put_char(b, ':');
            }
            put_value(b, m ? m->entries[i].val : l ? l->items[i] : R2_VFLT(v.v[i]), depth + 1);
        }
        put_char(b, m ? '}' : ']');
    } else {
        put(b, "null");
    }
}

r2_str *r2_json_encode_val(r2_vm *vm, r2_val v) {
    r2_buf b = {0};
    put_value(&b, v, 0);
    if (b.failed) r2_error(vm, "json_encode(): encoding failed");
    r2_str *text = b.failed ? NULL : r2_str_new(vm, b.data, (uint32_t)b.len);
    free(b.data);
    return text;
}

R2_BUILTIN(json_parse) {
    const r2_str *text = (const r2_str *)argv[0].obj;
    r2_val v;
    return r2_json_parse_str(vm, text->data, text->len, &v) ? v : R2_VNIL();
}

R2_BUILTIN(json_encode) {
    return r2_str_val(r2_json_encode_val(vm, argv[0]));
}
