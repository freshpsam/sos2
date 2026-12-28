/* Rabbit2 core built-ins: values, math, vectors, files and TCP sockets. */
#include "internal.h"
#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <sos2.h>
#include <sos2/system.h>
#include <sos2/terminal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ---- Terminal ---- */

void r2_term_print(const char *data, size_t len) {
    for (size_t i = 0; i < len; i++) term_putchar(data[i] ? data[i] : ' ');
}

/* A typed line's length, or -1 for Ctrl-C. */
int r2_term_input(char *buf, size_t cap) {
    size_t len = 0;
    for (;;) {
        int c = term_getchar();
        if (c == TERM_KEY_CTRL_C || c == '\n' || c == '\r') {
            term_putchar('\n');
            return c == TERM_KEY_CTRL_C ? -1 : (int)len;
        }
        if (c == TERM_KEY_BACKSPACE && len > 0) {
            len--;
            term_putchar('\b');
        } else if (c >= 32 && c < 127 && len + 1 < cap) {
            buf[len++] = (char)c;
            term_putchar((char)c);
        }
    }
}

bool r2_term_poll(void) {
    term_poll();
    return term_stop != 0;
}

void r2_print_error(const r2_vm *vm) {
    term_print("error: ");
    term_print(vm->error);
    term_putchar('\n');
    term_print(vm->trace);
}

/* ---- Files and assets ---- */

bool r2_resolve_path(const r2_vm *vm, const char *path, char out[USER_PATH_MAX + 1]) {
    if (sos2_path_absolute(path, out) != 0) return false;
    size_t root = vm->file_root ? strlen(vm->file_root) : 0;
    return root <= 1 ||
        (strncmp(out, vm->file_root, root) == 0 && (!out[root] || out[root] == '/'));
}

uint8_t *r2_read_file(const char *path, size_t limit, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    long size = fseek(f, 0, SEEK_END) == 0 ? ftell(f) : -1;
    rewind(f);
    uint8_t *data = size >= 0 && (size_t)size <= limit ? (uint8_t *)malloc((size_t)size + 1) : NULL;
    if (data && fread(data, 1, (size_t)size, f) != (size_t)size) {
        free(data);
        data = NULL;
    }
    fclose(f);
    if (!data) return NULL;
    data[size] = 0;
    *out_len = (size_t)size;
    return data;
}

static const uint8_t *find_asset(const r2_vm *vm, const char *path, size_t *out_len) {
    char rooted[256], name[USER_PATH_MAX + 1];
    snprintf(rooted, sizeof(rooted), "/%s", path);
    if (sos2_path_absolute(rooted, name) != 0) return NULL;
    size_t len = strlen(name + 1);
    for (uint32_t at = 0; at < vm->assets_size;) {
        r2_asset asset;
        memcpy(&asset, vm->assets + at, sizeof(asset));
        at += sizeof(asset);
        if (asset.name_len == len && memcmp(vm->assets + at, name + 1, len) == 0) {
            *out_len = asset.size;
            return vm->assets + at + len;
        }
        at += asset.name_len + asset.size;
    }
    return NULL;
}

const uint8_t *r2_read_asset(r2_vm *vm, const char *path, size_t *out_len, uint8_t **own) {
    char full[USER_PATH_MAX + 1];
    *own = NULL;
    const uint8_t *data = find_asset(vm, path, out_len);
    if (data) return data;
    if (r2_resolve_path(vm, path, full)) *own = r2_read_file(full, R2_ASSET_MAX, out_len);
    return *own;
}

void r2_buf_put(r2_buf *b, const void *data, size_t len) {
    if (b->failed) return;
    if (b->len + len > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        while (cap < b->len + len) cap *= 2;
        char *more = (char *)realloc(b->data, cap);
        if (!more) {
            b->failed = true;
            return;
        }
        b->data = more;
        b->cap = cap;
    }
    if (len) memcpy(b->data + b->len, data, len);
    b->len += len;
}

/* The file a script names, false for none or one outside the root. */
static bool file_path(const r2_vm *vm, r2_val path, char out[USER_PATH_MAX + 1]) {
    const r2_str *s = (const r2_str *)path.obj;
    return strlen(s->data) == s->len && r2_resolve_path(vm, s->data, out);
}

static R2_BUILTIN(read_file) {
    char full[USER_PATH_MAX + 1];
    size_t len;
    uint8_t *own;
    if (!file_path(vm, argv[0], full)) return R2_VNIL();
    const uint8_t *data = r2_read_asset(vm, ((r2_str *)argv[0].obj)->data, &len, &own);
    if (!data) return R2_VNIL();
    r2_val text = r2_str_val(r2_str_new(vm, (const char *)data, (uint32_t)len));
    free(own);
    return text;
}

static R2_BUILTIN(write_file) {
    const r2_str *text = (const r2_str *)argv[1].obj;
    char full[USER_PATH_MAX + 1];
    FILE *f = file_path(vm, argv[0], full) ? fopen(full, "wb") : NULL;
    if (!f) return R2_VBOOL(0);
    size_t n = fwrite(text->data, 1, text->len, f);
    return R2_VBOOL(fclose(f) == 0 && n == text->len);
}

static R2_BUILTIN(file_exists) {
    char full[USER_PATH_MAX + 1];
    struct stat st;
    size_t len;
    return R2_VBOOL(file_path(vm, argv[0], full) &&
                    (find_asset(vm, ((r2_str *)argv[0].obj)->data, &len) ||
                     stat(full, &st) == 0));
}

static R2_BUILTIN(file_list) {
    char full[USER_PATH_MAX + 1];
    DIR *d = file_path(vm, argv[0], full) ? opendir(full) : NULL;
    if (!d) return R2_VNIL();
    r2_list *l = r2_list_new(vm, 8);
    for (struct dirent *ent; l && (ent = readdir(d));) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        r2_list_push(vm, l, r2_str_val(r2_str_from_cstr(vm, ent->d_name)));
    }
    closedir(d);
    return R2_VOBJ(R2_LIST, l);
}

static R2_BUILTIN(file_delete) {
    char full[USER_PATH_MAX + 1];
    return R2_VBOOL(file_path(vm, argv[0], full) && unlink(full) == 0);
}

/* ---- Values ---- */

static R2_BUILTIN(type) {
    static const char *const names[] = {"nil", "bool", "int", "float", "vec2", "vec3", "vec4",
                                        "str", "list", "map", "func"};
    return r2_str_val(r2_str_from_cstr(vm, names[argv[0].type]));
}

static R2_BUILTIN(int) {
    r2_val a = argv[0];
    if (a.type == R2_INT || a.type == R2_BOOL) return R2_VINT(a.i);
    if (a.type == R2_FLOAT) {
        if (isnan(a.f)) return R2_VINT(0);
        if (a.f >= 2147483648.0f) return R2_VINT(INT32_MAX);
        if (a.f <= -2147483648.0f) return R2_VINT(INT32_MIN);
        return R2_VINT(a.f);
    }
    if (a.type != R2_STR) return r2_fail(vm, "int(): cannot convert value");
    /* As a literal: hexadecimal after 0x, else decimal, whatever its
     * leading zeros, which base 0 would take for octal. */
    const char *text = ((r2_str *)a.obj)->data;
    const char *digits = text + strspn(text, " \t\n\v\f\r");
    if (*digits == '-' || *digits == '+') digits++;
    bool hex = digits[0] == '0' && (digits[1] == 'x' || digits[1] == 'X');
    long long v = strtoll(text, NULL, hex ? 16 : 10);
    return R2_VINT(v > INT32_MAX ? INT32_MAX : v < INT32_MIN ? INT32_MIN : v);
}

static R2_BUILTIN(float) {
    r2_val a = argv[0];
    if (a.type == R2_FLOAT) return a;
    if (a.type == R2_INT || a.type == R2_BOOL) return R2_VFLT(a.i);
    if (a.type == R2_STR) return R2_VFLT(strtof(((r2_str *)a.obj)->data, NULL));
    return r2_fail(vm, "float(): cannot convert value");
}

static R2_BUILTIN(str) {
    return r2_str_val(r2_val_to_str(vm, argv[0]));
}

static R2_BUILTIN(len) {
    r2_val a = argv[0];
    if (a.type == R2_STR) return R2_VINT(((r2_str *)a.obj)->len);
    if (a.type == R2_LIST) return R2_VINT(((r2_list *)a.obj)->len);
    if (a.type == R2_MAP) return R2_VINT(((r2_map *)a.obj)->count);
    return r2_fail(vm, "len(): expected str, list, or map");
}

static R2_BUILTIN(print) {
    r2_str *s = r2_val_to_str(vm, argv[0]);
    if (!s) return R2_VNIL();
    vm->print_fn(s->data, s->len);
    vm->print_fn("\n", 1);
    return R2_VNIL();
}

static R2_BUILTIN(input) {
    char buf[512];
    int n = vm->input_fn(buf, sizeof(buf));
    return n < 0 ? r2_fail(vm, "stopped") : r2_str_val(r2_str_new(vm, buf, (uint32_t)n));
}

static R2_BUILTIN(ticks) {
    return R2_VINT(sos2_clock(USER_CLOCK_MONOTONIC) / 1000 & INT32_MAX);
}

static R2_BUILTIN(sleep) {
    if (argv[0].i <= 0) return R2_VNIL();
    uint64_t end = sos2_clock(USER_CLOCK_MONOTONIC) + (uint64_t)argv[0].i * 1000;
    for (;;) {
        if (vm->idle_fn) vm->idle_fn();
        if (vm->poll_fn()) return r2_fail(vm, "stopped");
        uint64_t now = sos2_clock(USER_CLOCK_MONOTONIC);
        if (now >= end) return R2_VNIL();
        uint64_t left = end - now;
        struct timespec ts = {0, (long)(left < 10000 ? left : 10000) * 1000};
        nanosleep(&ts, NULL);
    }
}

/* ---- Lists, maps and strings ---- */

static R2_BUILTIN(list) {
    int32_t n = argv[0].i;
    if (n < 0 || n > 1000000) return r2_fail(vm, "list(): invalid size");
    r2_list *l = r2_list_new(vm, (uint32_t)n);
    if (!l) return R2_VNIL();
    while (l->len < (uint32_t)n) l->items[l->len++] = argv[1];
    return R2_VOBJ(R2_LIST, l);
}

static R2_BUILTIN(push) {
    r2_list_push(vm, (r2_list *)argv[0].obj, argv[1]);
    return R2_VNIL();
}

static R2_BUILTIN(pop) {
    r2_list *l = (r2_list *)argv[0].obj;
    return l->len ? l->items[--l->len] : r2_fail(vm, "pop(): empty list");
}

static R2_BUILTIN(remove) {
    r2_list *l = (r2_list *)argv[0].obj;
    uint32_t i = (uint32_t)argv[1].i;
    if (i >= l->len) return r2_fail(vm, "remove(): index out of bounds");
    r2_val old = l->items[i];
    memmove(&l->items[i], &l->items[i + 1], (--l->len - i) * sizeof(r2_val));
    return old;
}

static R2_BUILTIN(keys) {
    r2_map *m = (r2_map *)argv[0].obj;
    r2_list *l = r2_list_new(vm, m->count);
    if (!l) return R2_VNIL();
    for (uint32_t i = 0; i < m->cap; i++) {
        if (r2_map_live(&m->entries[i])) l->items[l->len++] = R2_VOBJ(R2_STR, m->entries[i].key);
    }
    return R2_VOBJ(R2_LIST, l);
}

static R2_BUILTIN(has) {
    r2_val val;
    return R2_VBOOL(r2_map_get((r2_map *)argv[0].obj, (r2_str *)argv[1].obj, &val));
}

static R2_BUILTIN(del) {
    return R2_VBOOL(r2_map_del((r2_map *)argv[0].obj, (r2_str *)argv[1].obj));
}

static R2_BUILTIN(byte) {
    const r2_str *s = (const r2_str *)argv[0].obj;
    if ((uint32_t)argv[1].i >= s->len) return r2_fail(vm, "byte(): index out of bounds");
    return R2_VINT((unsigned char)s->data[argv[1].i]);
}

static R2_BUILTIN(chr) {
    char c = (char)argv[0].i;
    return r2_str_val(r2_str_new(vm, &c, 1));
}

static R2_BUILTIN(substr) {
    const r2_str *s = (const r2_str *)argv[0].obj;
    uint32_t start = argv[1].i > 0 ? (uint32_t)argv[1].i : 0;
    uint32_t len = argv[2].i > 0 ? (uint32_t)argv[2].i : 0;
    if (start > s->len) start = s->len;
    if (len > s->len - start) len = s->len - start;
    return r2_str_val(r2_str_new(vm, s->data + start, len));
}

/* ---- Math ---- */

#define MATH(name, value) static R2_BUILTIN(name) { return R2_VFLT(value); }
MATH(sin, sinf(argv[0].f))
MATH(cos, cosf(argv[0].f))
MATH(tan, tanf(argv[0].f))
MATH(asin, asinf(argv[0].f))
MATH(acos, acosf(argv[0].f))
MATH(atan2, atan2f(argv[0].f, argv[1].f))
MATH(sqrt, sqrtf(argv[0].f))
MATH(pow, powf(argv[0].f, argv[1].f))
MATH(floor, floorf(argv[0].f))
MATH(ceil, ceilf(argv[0].f))

static R2_BUILTIN(abs) {
    if (argv[0].type == R2_FLOAT) return R2_VFLT(fabsf(argv[0].f));
    if (argv[0].type != R2_INT) return r2_fail(vm, "abs(): expected int or float");
    return R2_VINT(argv[0].i < 0 ? 0 - (uint32_t)argv[0].i : (uint32_t)argv[0].i);
}

/* The one of two numbers that is less or, for max, more. */
static r2_val pick(r2_vm *vm, const char *name, r2_val a, r2_val b, bool more) {
    if (a.type != b.type) return r2_fail(vm, "%s(): type mismatch", name);
    if (a.type == R2_INT) return (more ? a.i > b.i : a.i < b.i) ? a : b;
    if (a.type == R2_FLOAT) return (more ? a.f > b.f : a.f < b.f) ? a : b;
    return r2_fail(vm, "%s(): expected int or float", name);
}

static R2_BUILTIN(min) { return pick(vm, "min", argv[0], argv[1], false); }
static R2_BUILTIN(max) { return pick(vm, "max", argv[0], argv[1], true); }

static R2_BUILTIN(clamp) {
    r2_val x = argv[0], lo = argv[1], hi = argv[2];
    if (x.type != lo.type || x.type != hi.type) return r2_fail(vm, "clamp(): type mismatch");
    if (x.type == R2_INT) return x.i < lo.i ? lo : x.i > hi.i ? hi : x;
    if (x.type == R2_FLOAT) return x.f < lo.f ? lo : x.f > hi.f ? hi : x;
    return r2_fail(vm, "clamp(): expected int or float");
}

static R2_BUILTIN(lerp) {
    r2_val r = argv[0];
    int dim = r.type == R2_FLOAT ? 1 : r2_vec_dim(r.type);
    if (r.type != argv[1].type) return r2_fail(vm, "lerp(): type mismatch");
    if (!dim) return r2_fail(vm, "lerp(): expected float or vec");
    for (int i = 0; i < dim; i++) r.v[i] += (argv[1].v[i] - r.v[i]) * argv[2].f;
    return r;
}

static uint32_t random_bits(r2_vm *vm) { /* xorshift64* */
    uint64_t x = vm->rng_state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    vm->rng_state = x;
    return (uint32_t)((x * 0x2545F4914F6CDD1Dull) >> 32);
}

static R2_BUILTIN(rand_seed) {
    vm->rng_state = (uint64_t)(uint32_t)argv[0].i << 32 ^ 0x9E3779B97F4A7C15ull; /* never 0 */
    return R2_VNIL();
}

static R2_BUILTIN(rand_int) {
    int32_t lo = argv[0].i, hi = argv[1].i;
    if (hi < lo) return r2_fail(vm, "rand_int(): hi < lo");
    return R2_VINT(lo + (int64_t)(random_bits(vm) % ((uint64_t)((int64_t)hi - lo) + 1)));
}

static R2_BUILTIN(rand_float) {
    return R2_VFLT((float)(random_bits(vm) >> 8) * (1.0f / 16777216.0f));
}

/* ---- Vectors and quaternions ---- */

static R2_BUILTIN(vec2) { return R2_VVEC2(argv[0].f, argv[1].f); }
static R2_BUILTIN(vec3) { return R2_VVEC3(argv[0].f, argv[1].f, argv[2].f); }
static R2_BUILTIN(vec4) { return R2_VVEC4(argv[0].f, argv[1].f, argv[2].f, argv[3].f); }

/* The components of a vector, or of two of one type; 0 with an error. */
static int vec_args(r2_vm *vm, const char *name, const r2_val *argv, int count) {
    int dim = r2_vec_dim(argv[0].type);
    if (dim && argv[count - 1].type == argv[0].type) return dim;
    r2_error(vm, "%s(): expected %s", name, count == 1 ? "vec" : "matching vecs");
    return 0;
}

static float dot(const float *a, const float *b, int dim) {
    float sum = 0.0f;
    for (int i = 0; i < dim; i++) sum += a[i] * b[i];
    return sum;
}

static R2_BUILTIN(dot) {
    return R2_VFLT(dot(argv[0].v, argv[1].v, vec_args(vm, "dot", argv, 2)));
}

static R2_BUILTIN(cross) {
    const float *a = argv[0].v, *b = argv[1].v;
    return R2_VVEC3(a[1] * b[2] - a[2] * b[1],
                    a[2] * b[0] - a[0] * b[2],
                    a[0] * b[1] - a[1] * b[0]);
}

static R2_BUILTIN(vlen) {
    return R2_VFLT(sqrtf(dot(argv[0].v, argv[0].v, vec_args(vm, "vlen", argv, 1))));
}

static R2_BUILTIN(norm) {
    r2_val r = argv[0];
    int dim = vec_args(vm, "norm", argv, 1);
    float len = sqrtf(dot(r.v, r.v, dim));
    float scale = len > 1e-8f ? 1.0f / len : 0.0f;
    for (int i = 0; i < dim; i++) r.v[i] *= scale;
    return r;
}

static R2_BUILTIN(dist) {
    r2_val d = argv[0];
    int dim = vec_args(vm, "dist", argv, 2);
    for (int i = 0; i < dim; i++) d.v[i] -= argv[1].v[i];
    return R2_VFLT(sqrtf(dot(d.v, d.v, dim)));
}

static R2_BUILTIN(reflect) {
    r2_val r = argv[0];
    int dim = vec_args(vm, "reflect", argv, 2);
    float along = dot(r.v, argv[1].v, dim);
    for (int i = 0; i < dim; i++) r.v[i] -= 2.0f * along * argv[1].v[i];
    return r;
}

/* Angles about x, then y, then z. */
void r2_quat_from_euler(float q[4], const float angles[3]) {
    float cx = cosf(angles[0] * 0.5f), sx = sinf(angles[0] * 0.5f);
    float cy = cosf(angles[1] * 0.5f), sy = sinf(angles[1] * 0.5f);
    float cz = cosf(angles[2] * 0.5f), sz = sinf(angles[2] * 0.5f);
    q[0] = sx * cy * cz - cx * sy * sz;
    q[1] = cx * sy * cz + sx * cy * sz;
    q[2] = cx * cy * sz - sx * sy * cz;
    q[3] = cx * cy * cz + sx * sy * sz;
}

/* False if it has no length, as between opposite ends. */
bool r2_quat_unit(float q[4]) {
    float len = sqrtf(dot(q, q, 4));
    if (!(len > 1e-8f)) return false;
    for (int i = 0; i < 4; i++) q[i] *= 1.0f / len;
    return true;
}

bool r2_quat_slerp(float out[4], const float a[4], const float b[4], float t) {
    float cosine = dot(a, b, 4), sign = 1.0f;
    if (cosine < 0.0f) {
        cosine = -cosine;
        sign = -1.0f;
    }
    float wa = 1.0f - t, wb = t;
    if (cosine <= 0.9995f) {
        float theta = acosf(cosine), scale = 1.0f / sinf(theta);
        wa = sinf(wa * theta) * scale;
        wb = sinf(t * theta) * scale;
    }
    for (int i = 0; i < 4; i++) out[i] = a[i] * wa + sign * b[i] * wb;
    return r2_quat_unit(out);
}

static R2_BUILTIN(quat_euler) {
    r2_val q = R2_VVEC4(0.0f, 0.0f, 0.0f, 0.0f);
    r2_quat_from_euler(q.v, argv[0].v);
    return q;
}

static R2_BUILTIN(quat_axis) {
    const float *axis = argv[0].v;
    float len = sqrtf(dot(axis, axis, 3));
    if (len < 1e-8f) return R2_VVEC4(0.0f, 0.0f, 0.0f, 1.0f);
    float s = sinf(argv[1].f * 0.5f) / len;
    return R2_VVEC4(axis[0] * s, axis[1] * s, axis[2] * s, cosf(argv[1].f * 0.5f));
}

static R2_BUILTIN(quat_mul) {
    const float *a = argv[0].v, *b = argv[1].v;
    return R2_VVEC4(a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1],
                    a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
                    a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3],
                    a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2]);
}

static R2_BUILTIN(quat_slerp) {
    r2_val q = R2_VVEC4(0.0f, 0.0f, 0.0f, 0.0f);
    r2_quat_slerp(q.v, argv[0].v, argv[1].v, argv[2].f);
    return q;
}

static R2_BUILTIN(quat_rotate) {
    const float *q = argv[0].v, *v = argv[1].v;
    /* v' = v + 2 * cross(q.xyz, cross(q.xyz, v) + q.w * v) */
    float tx = 2.0f * (q[1] * v[2] - q[2] * v[1]);
    float ty = 2.0f * (q[2] * v[0] - q[0] * v[2]);
    float tz = 2.0f * (q[0] * v[1] - q[1] * v[0]);
    return R2_VVEC3(v[0] + q[3] * tx + (q[1] * tz - q[2] * ty),
                    v[1] + q[3] * ty + (q[2] * tx - q[0] * tz),
                    v[2] + q[3] * tz + (q[0] * ty - q[1] * tx));
}

/* ---- TCP ---- */

/* A handle is the kernel's, which uses none twice. This process's own, for
 * the prompt to close at its end: Shell goes on. */
static int sockets[USER_NET_HANDLE_MAX];

static int *socket_slot(int handle) {
    for (unsigned i = 0; i < USER_NET_HANDLE_MAX; i++) {
        if (sockets[i] == handle) return &sockets[i];
    }
    return NULL;
}

static bool is_open(int32_t handle) {
    return handle && socket_slot(handle);
}

void r2_close_sockets(void) {
    for (unsigned i = 0; i < USER_NET_HANDLE_MAX; i++) {
        if (sockets[i]) (void)sos2_net_close(sockets[i]);
        sockets[i] = 0;
    }
}

static R2_BUILTIN(net_open) {
    int32_t port = argv[1].i;
    int *slot = socket_slot(0);
    if (port <= 0 || port > 65535 || !slot) return R2_VNIL();
    int handle = sos2_net_open(((r2_str *)argv[0].obj)->data, (unsigned)port);
    if (handle <= 0) return R2_VNIL();
    *slot = handle;
    return R2_VINT(handle);
}

static R2_BUILTIN(net_status) {
    const char *label = "closed";
    if (is_open(argv[0].i)) {
        struct user_net_status st;
        if (sos2_net_status(argv[0].i, &st) != 0 || st.state == USER_NET_FAILED) label = "failed";
        else label = st.state == USER_NET_CONNECTED ? "connected" : "connecting";
    }
    return r2_str_val(r2_str_from_cstr(vm, label));
}

static R2_BUILTIN(net_send) {
    const r2_str *s = (const r2_str *)argv[1].obj;
    if (!is_open(argv[0].i)) return R2_VINT(-1);
    if (s->len == 0) return R2_VINT(0);
    int n = sos2_net_write(argv[0].i, s->data, s->len > USER_NET_IO_MAX ? USER_NET_IO_MAX : s->len);
    return R2_VINT(n == -EAGAIN ? 0 : n < 0 ? -1 : n);
}

static R2_BUILTIN(net_recv) {
    char buf[4096];
    int n = is_open(argv[0].i) ? sos2_net_read(argv[0].i, buf, sizeof(buf)) : 0;
    if (n == -EAGAIN) return r2_str_val(r2_str_new(vm, "", 0));
    return n > 0 ? r2_str_val(r2_str_new(vm, buf, (uint32_t)n)) : R2_VNIL();
}

static R2_BUILTIN(net_close) {
    if (!is_open(argv[0].i)) return R2_VBOOL(0);
    (void)sos2_net_close(argv[0].i);
    *socket_slot(argv[0].i) = 0;
    return R2_VBOOL(1);
}

/* ---- The table ---- */

R2_BUILTIN(json_parse); /* json.c */
R2_BUILTIN(json_encode);

#define CORE(name, args) {#name, r2_b_##name, args, NULL}
/* The order of these and of r2_runtime_builtins numbers the globals of an
 * app's bytecode. */
static const r2_builtin core[] = {
    CORE(type, "*"), CORE(int, "*"), CORE(float, "*"), CORE(str, "*"), CORE(len, "*"),
    CORE(print, "*"), CORE(input, ""), CORE(ticks, ""), CORE(sleep, "i"), CORE(list, "i*"),
    CORE(push, "l*"), CORE(pop, "l"), CORE(remove, "li"), CORE(keys, "m"), CORE(has, "ms"),
    CORE(del, "ms"), CORE(byte, "si"), CORE(chr, "i"), CORE(substr, "sii"), CORE(sin, "f"),
    CORE(cos, "f"), CORE(tan, "f"), CORE(asin, "f"), CORE(acos, "f"), CORE(atan2, "ff"),
    CORE(sqrt, "f"), CORE(pow, "ff"), CORE(abs, "*"), CORE(floor, "f"), CORE(ceil, "f"),
    CORE(min, "**"), CORE(max, "**"), CORE(clamp, "***"), CORE(lerp, "**f"), CORE(rand_seed, "i"),
    CORE(rand_int, "ii"), CORE(rand_float, ""), CORE(vec2, "ff"), CORE(vec3, "fff"),
    CORE(vec4, "ffff"), CORE(dot, "**"), CORE(cross, "33"), CORE(vlen, "*"), CORE(norm, "*"),
    CORE(dist, "**"), CORE(reflect, "**"), CORE(quat_euler, "3"), CORE(quat_axis, "3f"),
    CORE(quat_mul, "44"), CORE(quat_slerp, "44f"), CORE(quat_rotate, "43"), CORE(json_parse, "s"),
    CORE(json_encode, "*"), CORE(read_file, "s"), CORE(write_file, "ss"), CORE(file_exists, "s"),
    CORE(file_list, "s"), CORE(file_delete, "s"), CORE(net_open, "si"), CORE(net_status, "i"),
    CORE(net_send, "is"), CORE(net_recv, "i"), CORE(net_close, "i"),
};

static void add_builtins(r2_vm *vm, const r2_builtin *defs, size_t count) {
    for (size_t i = 0; i < count && !vm->has_error; i++) {
        r2_str *name = r2_str_from_cstr(vm, defs[i].name);
        r2_native *native = r2_native_new(vm, &defs[i]);
        if (name && native) r2_add_global(vm, name, R2_VOBJ(R2_FN, native));
    }
}

void r2_register_builtins(r2_vm *vm) {
    add_builtins(vm, core, sizeof(core) / sizeof(core[0]));
    add_builtins(vm, r2_runtime_builtins,
                 sizeof(r2_runtime_builtins) / sizeof(r2_runtime_builtins[0]));
    vm->builtin_count = vm->global_count;
}
