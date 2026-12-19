/* Rabbit2 core builtins, math/vec/quat, JSON, files, TCP sockets, and REPL. */
#include "rabbit2.h"
#include "r2_internal.h"
#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef RABBIT2_HOST_TEST
#include <sos2.h>
#include <sos2/terminal.h>
#include "../terminal/readline.h"
#endif

/* ---- Path Normalization & Sandboxing ---- */

void r2_normalize_path(char *path) {
    int r = 0, w = 1;
    while (path[r] == '/') r++;
    path[0] = '/';
    while (path[r]) {
        int start = r;
        while (path[r] && path[r] != '/') r++;
        int len = r - start;
        while (path[r] == '/') r++;
        if (len == 1 && path[start] == '.') continue;
        if (len == 2 && path[start] == '.' && path[start + 1] == '.') {
            while (w > 1 && path[w - 1] != '/') w--;
            if (w > 1) w--;
            continue;
        }
        if (w > 1) path[w++] = '/';
        memmove(path + w, path + start, (size_t)len);
        w += len;
    }
    path[w] = '\0';
}

static bool resolve_abs(const char *path, char *out, size_t cap) {
    if (!path || !path[0]) return false;
    if (path[0] == '/') {
        if (strlen(path) >= cap) return false;
        strcpy(out, path);
    } else {
        char cwd[512];
        if (!getcwd(cwd, sizeof(cwd))) return false;
        int n = snprintf(out, cap, "%s/%s", cwd, path);
        if (n < 0 || (size_t)n >= cap) return false;
    }
    r2_normalize_path(out);
    return true;
}

bool r2_resolve_path(const r2_vm *vm, const char *path, char *out, size_t cap) {
    if (!path || !path[0]) return false;
    if (!vm->file_root) {
        if (out) {
            if (strlen(path) >= cap) return false;
            strcpy(out, path);
        }
        return true;
    }
    char root[512];
    if (!resolve_abs(vm->file_root, root, sizeof(root))) return false;
    char full[600];
    if (path[0] == '/') {
        if (strlen(path) >= sizeof(full)) return false;
        strcpy(full, path);
        r2_normalize_path(full);
    } else if (strcmp(root, "/") == 0) {
        int n = snprintf(full, sizeof(full), "/%s", path);
        if (n < 0 || (size_t)n >= sizeof(full)) return false;
        r2_normalize_path(full);
    } else {
        /* If path already starts with vm->file_root (e.g. relative import "sub/util.ra2"
         * when file_root is "sub"), resolve against cwd; otherwise against root. */
        size_t raw_rlen = strlen(vm->file_root);
        bool has_rel_root = vm->file_root[0] != '/' &&
                            strncmp(path, vm->file_root, raw_rlen) == 0 &&
                            (path[raw_rlen] == '/' || path[raw_rlen] == '\0');
        if (has_rel_root) {
            if (!resolve_abs(path, full, sizeof(full))) return false;
        } else {
            int n = snprintf(full, sizeof(full), "%s/%s", root, path);
            if (n < 0 || (size_t)n >= sizeof(full)) return false;
            r2_normalize_path(full);
        }
    }
    if (strcmp(root, "/") != 0) {
        size_t rlen = strlen(root);
        if (strncmp(full, root, rlen) != 0 || (full[rlen] != '\0' && full[rlen] != '/')) {
            return false;
        }
    }
    if (out) {
        if (strlen(full) >= cap) return false;
        strcpy(out, full);
    }
    return true;
}

bool r2_allowed_path(const r2_vm *vm, const char *path) {
    return r2_resolve_path(vm, path, NULL, 0);
}

uint8_t *r2_read_asset_or_file(r2_vm *vm, const char *path, size_t *out_len) {
    if (!path || !path[0]) return NULL;
    size_t blen = 0;
    const uint8_t *bdata = r2_bundle_find_asset(&vm->assets, path, &blen);
    if (bdata) {
        uint8_t *copy = (uint8_t *)malloc(blen ? blen : 1);
        if (!copy) return NULL;
        if (blen) memcpy(copy, bdata, blen);
        *out_len = blen;
        return copy;
    }
    char resolved[600];
    if (!r2_resolve_path(vm, path, resolved, sizeof(resolved))) return NULL;
    FILE *f = fopen(resolved, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 0 || sz > 64 * 1024 * 1024) { fclose(f); return NULL; }
    rewind(f);
    uint8_t *buf = (uint8_t *)malloc(sz ? (size_t)sz : 1);
    if (!buf) { fclose(f); return NULL; }
    size_t n = sz > 0 ? fread(buf, 1, (size_t)sz, f) : 0;
    bool err = ferror(f) != 0;
    fclose(f);
    if (err || n != (size_t)sz) { free(buf); return NULL; }
    *out_len = n;
    return buf;
}

/* ---- Helpers for Builtins ---- */

static bool expect_type(r2_vm *vm, r2_val v, r2_val_type t, const char *fn) {
    if (v.type != t) {
        r2_error(vm, "%s: wrong argument type", fn);
        return false;
    }
    return true;
}

static uint64_t monotonic_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static uint32_t rng_next_u32(r2_vm *vm) {
    /* xorshift64* */
    uint64_t x = vm->rng_state ? vm->rng_state : 0x853c49e6748fea9bull;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    vm->rng_state = x;
    return (uint32_t)((x * 0x2545F4914F6CDD1Dull) >> 32);
}

/* ---- Core & Type Builtins ---- */

static r2_val b_type(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    const char *nm = "nil";
    switch (argv[0].type) {
        case R2_NIL:   nm = "nil"; break;
        case R2_BOOL:  nm = "bool"; break;
        case R2_INT:   nm = "int"; break;
        case R2_FLOAT: nm = "float"; break;
        case R2_VEC2:  nm = "vec2"; break;
        case R2_VEC3:  nm = "vec3"; break;
        case R2_VEC4:  nm = "vec4"; break;
        case R2_STR:   nm = "str"; break;
        case R2_LIST:  nm = "list"; break;
        case R2_MAP:   nm = "map"; break;
        case R2_FN:    nm = "func"; break;
        default:       nm = "nil"; break;
    }
    r2_str *s = r2_str_from_cstr(vm, nm);
    return s ? R2_VOBJ(R2_STR, s) : R2_VNIL();
}

static r2_val b_int(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    r2_val a = argv[0];
    if (a.type == R2_INT) return a;
    if (a.type == R2_BOOL) return R2_VINT(a.i);
    if (a.type == R2_FLOAT) {
        if (isnan(a.f)) return R2_VINT(0);
        if (a.f >= 2147483647.0f) return R2_VINT(2147483647);
        if (a.f <= -2147483648.0f) return R2_VINT(-2147483647 - 1);
        return R2_VINT((int32_t)a.f);
    }
    if (a.type == R2_STR) {
        r2_str *s = (r2_str *)a.obj;
        long long v = strtoll(s->data, NULL, 0);
        if (v > 2147483647ll) v = 2147483647ll;
        if (v < -2147483648ll) v = -2147483648ll;
        return R2_VINT((int32_t)v);
    }
    r2_error(vm, "int(): cannot convert value");
    return R2_VNIL();
}

static r2_val b_float(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    r2_val a = argv[0];
    if (a.type == R2_FLOAT) return a;
    if (a.type == R2_INT || a.type == R2_BOOL) return R2_VFLT((float)a.i);
    if (a.type == R2_STR) return R2_VFLT(strtof(((r2_str *)a.obj)->data, NULL));
    r2_error(vm, "float(): cannot convert value");
    return R2_VNIL();
}

static r2_val b_str(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    r2_str *s = r2_val_to_str(vm, argv[0]);
    return s ? R2_VOBJ(R2_STR, s) : R2_VNIL();
}

static r2_val b_len(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    r2_val a = argv[0];
    if (a.type == R2_STR) return R2_VINT((int32_t)((r2_str *)a.obj)->len);
    if (a.type == R2_LIST) return R2_VINT((int32_t)((r2_list *)a.obj)->len);
    if (a.type == R2_MAP) return R2_VINT((int32_t)((r2_map *)a.obj)->count);
    r2_error(vm, "len(): expected str, list, or map");
    return R2_VNIL();
}

static r2_val b_print(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    r2_str *s = r2_val_to_str(vm, argv[0]);
    if (!s) return R2_VNIL();
    if (vm->print_fn) {
        vm->print_fn(vm->io_ctx, s->data, s->len);
        vm->print_fn(vm->io_ctx, "\n", 1);
    } else {
        fwrite(s->data, 1, s->len, stdout);
        fputc('\n', stdout);
    }
    return R2_VNIL();
}

static r2_val b_input(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc; (void)argv;
    char buf[512];
    int n = -1;
    if (vm->input_fn) {
        n = vm->input_fn(vm->io_ctx, buf, sizeof(buf));
        if (n < 0) {
            r2_error(vm, "stopped");
            return R2_VNIL();
        }
    } else {
        if (!fgets(buf, sizeof(buf), stdin)) {
            r2_str *e = r2_str_new(vm, "", 0);
            return e ? R2_VOBJ(R2_STR, e) : R2_VNIL();
        }
        n = (int)strlen(buf);
        while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) n--;
    }
    r2_str *s = r2_str_new(vm, buf, (uint32_t)n);
    return s ? R2_VOBJ(R2_STR, s) : R2_VNIL();
}

static r2_val b_ticks(r2_vm *vm, int argc, r2_val *argv) {
    (void)vm; (void)argc; (void)argv;
    return R2_VINT((int32_t)((monotonic_us() / 1000ull) & 0x7FFFFFFFull));
}

static r2_val b_sleep(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_INT, "sleep")) return R2_VNIL();
    int32_t ms = argv[0].i;
    if (ms <= 0) return R2_VNIL();
    uint64_t end = monotonic_us() + (uint64_t)ms * 1000ull;
    for (;;) {
#ifdef RABBIT2_RUNTIME
        r2_platform_audio_pump(vm);
#endif
        if (vm->poll_fn && vm->poll_fn(vm->io_ctx)) {
            r2_error(vm, "stopped");
            return R2_VNIL();
        }
        uint64_t now = monotonic_us();
        if (now >= end) break;
        uint64_t left = end - now;
        struct timespec ts = {0, (long)(left < 10000ull ? left : 10000ull) * 1000L};
        nanosleep(&ts, NULL);
    }
    return R2_VNIL();
}

/* ---- Collections & String Builtins ---- */

static r2_val b_list(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_INT, "list")) return R2_VNIL();
    int32_t n = argv[0].i;
    if (n < 0 || n > 1000000) { r2_error(vm, "list(): invalid size"); return R2_VNIL(); }
    r2_gc_push(vm, argv[1]);
    r2_list *l = r2_list_new(vm, (uint32_t)n);
    r2_val fill = vm->troots[vm->ntroot - 1];
    r2_gc_pop(vm, 1);
    if (!l) return R2_VNIL();
    for (int32_t i = 0; i < n; i++) l->items[i] = fill;
    l->len = (uint32_t)n;
    return R2_VOBJ(R2_LIST, l);
}

static r2_val b_push(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_LIST, "push")) return R2_VNIL();
    r2_list_push(vm, (r2_list *)argv[0].obj, argv[1]);
    return R2_VNIL();
}

static r2_val b_pop(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_LIST, "pop")) return R2_VNIL();
    r2_list *l = (r2_list *)argv[0].obj;
    if (l->len == 0) { r2_error(vm, "pop(): empty list"); return R2_VNIL(); }
    return l->items[--l->len];
}

static r2_val b_remove(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_LIST, "remove") ||
        !expect_type(vm, argv[1], R2_INT, "remove")) return R2_VNIL();
    r2_list *l = (r2_list *)argv[0].obj;
    int32_t idx = argv[1].i;
    if (idx < 0 || (uint32_t)idx >= l->len) {
        r2_error(vm, "remove(): index out of bounds");
        return R2_VNIL();
    }
    r2_val old = l->items[idx];
    uint32_t tail = l->len - 1 - (uint32_t)idx;
    if (tail) memmove(&l->items[idx], &l->items[idx + 1], tail * sizeof(r2_val));
    l->len--;
    return old;
}

static r2_val b_keys(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_MAP, "keys")) return R2_VNIL();
    r2_map *m = (r2_map *)argv[0].obj;
    r2_gc_push(vm, argv[0]);
    r2_list *l = r2_list_new(vm, m->count);
    r2_gc_pop(vm, 1);
    if (!l) return R2_VNIL();
    for (uint32_t i = 0; i < m->cap; i++) {
        r2_str *k = m->entries[i].key;
        if (k && k != R2_MAP_TOMBSTONE) {
            l->items[l->len++] = R2_VOBJ(R2_STR, k);
        }
    }
    return R2_VOBJ(R2_LIST, l);
}

static r2_val b_has(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_MAP, "has") ||
        !expect_type(vm, argv[1], R2_STR, "has")) return R2_VNIL();
    return R2_VBOOL(r2_map_get((r2_map *)argv[0].obj, (r2_str *)argv[1].obj, NULL));
}

static r2_val b_del(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_MAP, "del") ||
        !expect_type(vm, argv[1], R2_STR, "del")) return R2_VNIL();
    return R2_VBOOL(r2_map_del((r2_map *)argv[0].obj, (r2_str *)argv[1].obj));
}

static r2_val b_byte(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_STR, "byte") ||
        !expect_type(vm, argv[1], R2_INT, "byte")) return R2_VNIL();
    r2_str *s = (r2_str *)argv[0].obj;
    int32_t idx = argv[1].i;
    if (idx < 0 || (uint32_t)idx >= s->len) {
        r2_error(vm, "byte(): index out of bounds");
        return R2_VNIL();
    }
    return R2_VINT((unsigned char)s->data[idx]);
}

static r2_val b_chr(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_INT, "chr")) return R2_VNIL();
    char ch = (char)(argv[0].i & 0xFF);
    r2_str *s = r2_str_new(vm, &ch, 1);
    return s ? R2_VOBJ(R2_STR, s) : R2_VNIL();
}

static r2_val b_substr(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_STR, "substr") ||
        !expect_type(vm, argv[1], R2_INT, "substr") ||
        !expect_type(vm, argv[2], R2_INT, "substr")) return R2_VNIL();
    r2_str *s = (r2_str *)argv[0].obj;
    int32_t start = argv[1].i, len = argv[2].i;
    if (start < 0) start = 0;
    if (len < 0) len = 0;
    if ((uint32_t)start >= s->len) {
        r2_str *empty = r2_str_new(vm, "", 0);
        return empty ? R2_VOBJ(R2_STR, empty) : R2_VNIL();
    }
    uint32_t avail = s->len - (uint32_t)start;
    uint32_t take = (uint32_t)len < avail ? (uint32_t)len : avail;
    r2_str *out = r2_str_new(vm, s->data + start, take);
    return out ? R2_VOBJ(R2_STR, out) : R2_VNIL();
}

/* ---- Math, Vector, Quaternion & RNG Builtins ---- */

#define DEF_MATH1(name, fn) \
static r2_val b_##name(r2_vm *vm, int argc, r2_val *argv) { \
    (void)argc; \
    if (!expect_type(vm, argv[0], R2_FLOAT, #name)) return R2_VNIL(); \
    return R2_VFLT(fn(argv[0].f)); \
}
DEF_MATH1(sin, sinf)
DEF_MATH1(cos, cosf)
DEF_MATH1(tan, tanf)
DEF_MATH1(asin, asinf)
DEF_MATH1(acos, acosf)
DEF_MATH1(sqrt, sqrtf)
DEF_MATH1(floor, floorf)
DEF_MATH1(ceil, ceilf)

static r2_val b_atan2(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_FLOAT, "atan2") ||
        !expect_type(vm, argv[1], R2_FLOAT, "atan2")) return R2_VNIL();
    return R2_VFLT(atan2f(argv[0].f, argv[1].f));
}

static r2_val b_pow(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_FLOAT, "pow") ||
        !expect_type(vm, argv[1], R2_FLOAT, "pow")) return R2_VNIL();
    return R2_VFLT(powf(argv[0].f, argv[1].f));
}

static r2_val b_abs(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type == R2_FLOAT) return R2_VFLT(fabsf(argv[0].f));
    if (argv[0].type == R2_INT) {
        int32_t v = argv[0].i;
        return R2_VINT(v < 0 ? (int32_t)(0u - (uint32_t)v) : v);
    }
    r2_error(vm, "abs(): expected int or float");
    return R2_VNIL();
}

static r2_val b_min(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != argv[1].type) { r2_error(vm, "min(): type mismatch"); return R2_VNIL(); }
    if (argv[0].type == R2_INT) return R2_VINT(argv[0].i < argv[1].i ? argv[0].i : argv[1].i);
    if (argv[0].type == R2_FLOAT) return R2_VFLT(argv[0].f < argv[1].f ? argv[0].f : argv[1].f);
    r2_error(vm, "min(): expected int or float");
    return R2_VNIL();
}

static r2_val b_max(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != argv[1].type) { r2_error(vm, "max(): type mismatch"); return R2_VNIL(); }
    if (argv[0].type == R2_INT) return R2_VINT(argv[0].i > argv[1].i ? argv[0].i : argv[1].i);
    if (argv[0].type == R2_FLOAT) return R2_VFLT(argv[0].f > argv[1].f ? argv[0].f : argv[1].f);
    r2_error(vm, "max(): expected int or float");
    return R2_VNIL();
}

static r2_val b_clamp(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != argv[1].type || argv[0].type != argv[2].type) {
        r2_error(vm, "clamp(): type mismatch");
        return R2_VNIL();
    }
    if (argv[0].type == R2_INT) {
        int32_t x = argv[0].i, lo = argv[1].i, hi = argv[2].i;
        return R2_VINT(x < lo ? lo : x > hi ? hi : x);
    }
    if (argv[0].type == R2_FLOAT) {
        float x = argv[0].f, lo = argv[1].f, hi = argv[2].f;
        return R2_VFLT(x < lo ? lo : x > hi ? hi : x);
    }
    r2_error(vm, "clamp(): expected int or float");
    return R2_VNIL();
}

static r2_val b_lerp(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[2], R2_FLOAT, "lerp") || argv[0].type != argv[1].type) {
        r2_error(vm, "lerp(): type mismatch");
        return R2_VNIL();
    }
    float t = argv[2].f;
    if (argv[0].type == R2_FLOAT) return R2_VFLT(argv[0].f + (argv[1].f - argv[0].f) * t);
    if (argv[0].type == R2_VEC2 || argv[0].type == R2_VEC3 || argv[0].type == R2_VEC4) {
        r2_val r = argv[0];
        int d = argv[0].type == R2_VEC2 ? 2 : argv[0].type == R2_VEC3 ? 3 : 4;
        for (int i = 0; i < d; i++) r.v[i] = argv[0].v[i] + (argv[1].v[i] - argv[0].v[i]) * t;
        return r;
    }
    r2_error(vm, "lerp(): expected float or vec");
    return R2_VNIL();
}

static r2_val b_rand_seed(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_INT, "rand_seed")) return R2_VNIL();
    vm->rng_state = ((uint64_t)(uint32_t)argv[0].i << 32) ^ 0x9E3779B97F4A7C15ull;
    if (!vm->rng_state) vm->rng_state = 1;
    return R2_VNIL();
}

static r2_val b_rand_int(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_INT, "rand_int") ||
        !expect_type(vm, argv[1], R2_INT, "rand_int")) return R2_VNIL();
    int32_t lo = argv[0].i, hi = argv[1].i;
    if (hi < lo) { r2_error(vm, "rand_int(): hi < lo"); return R2_VNIL(); }
    uint64_t span = (uint64_t)((int64_t)hi - (int64_t)lo) + 1ull;
    uint32_t r = rng_next_u32(vm);
    return R2_VINT((int32_t)((int64_t)lo + (int64_t)((uint64_t)r % span)));
}

static r2_val b_rand_float(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc; (void)argv;
    return R2_VFLT((float)(rng_next_u32(vm) >> 8) * (1.0f / 16777216.0f));
}

static r2_val b_vec2(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_FLOAT, "vec2") ||
        !expect_type(vm, argv[1], R2_FLOAT, "vec2")) return R2_VNIL();
    return R2_VVEC2(argv[0].f, argv[1].f);
}

static r2_val b_vec3(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_FLOAT, "vec3") ||
        !expect_type(vm, argv[1], R2_FLOAT, "vec3") ||
        !expect_type(vm, argv[2], R2_FLOAT, "vec3")) return R2_VNIL();
    return R2_VVEC3(argv[0].f, argv[1].f, argv[2].f);
}

static r2_val b_vec4(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_FLOAT, "vec4") ||
        !expect_type(vm, argv[1], R2_FLOAT, "vec4") ||
        !expect_type(vm, argv[2], R2_FLOAT, "vec4") ||
        !expect_type(vm, argv[3], R2_FLOAT, "vec4")) return R2_VNIL();
    return R2_VVEC4(argv[0].f, argv[1].f, argv[2].f, argv[3].f);
}

static int vdim(r2_val v) {
    return v.type == R2_VEC2 ? 2 : v.type == R2_VEC3 ? 3 : v.type == R2_VEC4 ? 4 : 0;
}

static r2_val b_dot(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    int d = vdim(argv[0]);
    if (!d || argv[0].type != argv[1].type) { r2_error(vm, "dot(): expected matching vecs"); return R2_VNIL(); }
    float s = 0.0f;
    for (int i = 0; i < d; i++) s += argv[0].v[i] * argv[1].v[i];
    return R2_VFLT(s);
}

static r2_val b_cross(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_VEC3, "cross") ||
        !expect_type(vm, argv[1], R2_VEC3, "cross")) return R2_VNIL();
    const float *a = argv[0].v, *b = argv[1].v;
    return R2_VVEC3(a[1] * b[2] - a[2] * b[1],
                    a[2] * b[0] - a[0] * b[2],
                    a[0] * b[1] - a[1] * b[0]);
}

static r2_val b_vlen(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    int d = vdim(argv[0]);
    if (!d) { r2_error(vm, "vlen(): expected vec"); return R2_VNIL(); }
    float s = 0.0f;
    for (int i = 0; i < d; i++) s += argv[0].v[i] * argv[0].v[i];
    return R2_VFLT(sqrtf(s));
}

static r2_val b_norm(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    int d = vdim(argv[0]);
    if (!d) { r2_error(vm, "norm(): expected vec"); return R2_VNIL(); }
    float s = 0.0f;
    for (int i = 0; i < d; i++) s += argv[0].v[i] * argv[0].v[i];
    float len = sqrtf(s);
    r2_val r = argv[0];
    if (len > 1e-8f) {
        float inv = 1.0f / len;
        for (int i = 0; i < d; i++) r.v[i] *= inv;
    } else {
        for (int i = 0; i < d; i++) r.v[i] = 0.0f;
    }
    return r;
}

static r2_val b_dist(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    int d = vdim(argv[0]);
    if (!d || argv[0].type != argv[1].type) { r2_error(vm, "dist(): expected matching vecs"); return R2_VNIL(); }
    float s = 0.0f;
    for (int i = 0; i < d; i++) {
        float diff = argv[0].v[i] - argv[1].v[i];
        s += diff * diff;
    }
    return R2_VFLT(sqrtf(s));
}

static r2_val b_reflect(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    int d = vdim(argv[0]);
    if (!d || argv[0].type != argv[1].type) { r2_error(vm, "reflect(): expected matching vecs"); return R2_VNIL(); }
    float dot = 0.0f;
    for (int i = 0; i < d; i++) dot += argv[0].v[i] * argv[1].v[i];
    r2_val r = argv[0];
    for (int i = 0; i < d; i++) r.v[i] = argv[0].v[i] - 2.0f * dot * argv[1].v[i];
    return r;
}

static r2_val b_quat_euler(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_VEC3, "quat_euler")) return R2_VNIL();
    /* YXZ (yaw, pitch, roll) or XYZ intrinsic -> standard ZYX Euler: rotZ * rotY * rotX */
    float hx = argv[0].v[0] * 0.5f, hy = argv[0].v[1] * 0.5f, hz = argv[0].v[2] * 0.5f;
    float cx = cosf(hx), sx = sinf(hx);
    float cy = cosf(hy), sy = sinf(hy);
    float cz = cosf(hz), sz = sinf(hz);
    return R2_VVEC4(sx * cy * cz - cx * sy * sz,
                    cx * sy * cz + sx * cy * sz,
                    cx * cy * sz - sx * sy * cz,
                    cx * cy * cz + sx * sy * sz);
}

static r2_val b_quat_axis(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_VEC3, "quat_axis") ||
        !expect_type(vm, argv[1], R2_FLOAT, "quat_axis")) return R2_VNIL();
    float ax = argv[0].v[0], ay = argv[0].v[1], az = argv[0].v[2];
    float len = sqrtf(ax * ax + ay * ay + az * az);
    if (len < 1e-8f) return R2_VVEC4(0.0f, 0.0f, 0.0f, 1.0f);
    float s = sinf(argv[1].f * 0.5f) / len;
    return R2_VVEC4(ax * s, ay * s, az * s, cosf(argv[1].f * 0.5f));
}

static r2_val b_quat_mul(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_VEC4, "quat_mul") ||
        !expect_type(vm, argv[1], R2_VEC4, "quat_mul")) return R2_VNIL();
    const float *a = argv[0].v, *b = argv[1].v;
    return R2_VVEC4(a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1],
                    a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
                    a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3],
                    a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2]);
}

static r2_val b_quat_slerp(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_VEC4, "quat_slerp") ||
        !expect_type(vm, argv[1], R2_VEC4, "quat_slerp") ||
        !expect_type(vm, argv[2], R2_FLOAT, "quat_slerp")) return R2_VNIL();
    float ax = argv[0].v[0], ay = argv[0].v[1], az = argv[0].v[2], aw = argv[0].v[3];
    float bx = argv[1].v[0], by = argv[1].v[1], bz = argv[1].v[2], bw = argv[1].v[3];
    float t = argv[2].f;
    float dot = ax * bx + ay * by + az * bz + aw * bw;
    if (dot < 0.0f) {
        dot = -dot;
        bx = -bx; by = -by; bz = -bz; bw = -bw;
    }
    float w0, w1;
    if (dot > 0.9995f) {
        w0 = 1.0f - t;
        w1 = t;
    } else {
        float theta = acosf(dot > 1.0f ? 1.0f : dot);
        float inv_sin = 1.0f / sinf(theta);
        w0 = sinf((1.0f - t) * theta) * inv_sin;
        w1 = sinf(t * theta) * inv_sin;
    }
    float rx = ax * w0 + bx * w1, ry = ay * w0 + by * w1;
    float rz = az * w0 + bz * w1, rw = aw * w0 + bw * w1;
    float len = sqrtf(rx * rx + ry * ry + rz * rz + rw * rw);
    if (len > 1e-8f) {
        float inv = 1.0f / len;
        rx *= inv; ry *= inv; rz *= inv; rw *= inv;
    }
    return R2_VVEC4(rx, ry, rz, rw);
}

static r2_val b_quat_rotate(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_VEC4, "quat_rotate") ||
        !expect_type(vm, argv[1], R2_VEC3, "quat_rotate")) return R2_VNIL();
    const float *q = argv[0].v, *v = argv[1].v;
    /* v' = v + 2 * cross(q.xyz, cross(q.xyz, v) + q.w * v) */
    float tx = 2.0f * (q[1] * v[2] - q[2] * v[1]);
    float ty = 2.0f * (q[2] * v[0] - q[0] * v[2]);
    float tz = 2.0f * (q[0] * v[1] - q[1] * v[0]);
    return R2_VVEC3(v[0] + q[3] * tx + (q[1] * tz - q[2] * ty),
                    v[1] + q[3] * ty + (q[2] * tx - q[0] * tz),
                    v[2] + q[3] * tz + (q[0] * ty - q[1] * tx));
}

/* ---- JSON Parser & Serializer (shared with .glb loader) ---- */

typedef struct {
    r2_vm *vm;
    const char *s;
    size_t len;
    size_t pos;
    int depth;
} json_p_t;

static void jp_ws(json_p_t *p) {
    while (p->pos < p->len) {
        char c = p->s[p->pos];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') p->pos++;
        else break;
    }
}

static int j_hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool jp_code_unit(json_p_t *p, uint32_t *unit) {
    if (p->len - p->pos < 4) return false;
    *unit = 0;
    for (int i = 0; i < 4; ++i) {
        int digit = j_hex(p->s[p->pos++]);
        if (digit < 0) return false;
        *unit = (*unit << 4) | (uint32_t)digit;
    }
    return true;
}

static r2_str *jp_string(json_p_t *p) {
    if (p->pos >= p->len || p->s[p->pos] != '"') return NULL;
    p->pos++;
    size_t cap = 64, len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) return NULL;
    while (p->pos < p->len && p->s[p->pos] != '"') {
        unsigned char c = (unsigned char)p->s[p->pos++];
        if (c < 0x20) { free(buf); return NULL; }
        if (len + 4 >= cap) {
            cap *= 2;
            char *nb = (char *)realloc(buf, cap);
            if (!nb) { free(buf); return NULL; }
            buf = nb;
        }
        if (c == '\\') {
            if (p->pos >= p->len) { free(buf); return NULL; }
            char e = p->s[p->pos++];
            if (e == '"' || e == '\\' || e == '/') buf[len++] = e;
            else if (e == 'b') buf[len++] = '\b';
            else if (e == 'f') buf[len++] = '\f';
            else if (e == 'n') buf[len++] = '\n';
            else if (e == 'r') buf[len++] = '\r';
            else if (e == 't') buf[len++] = '\t';
            else if (e == 'u') {
                uint32_t cp;
                if (!jp_code_unit(p, &cp)) { free(buf); return NULL; }
                /* JSON escapes use UTF-16. A pair must become a single
                 * valid UTF-8 character, including in nested tool JSON. */
                if (cp >= 0xD800 && cp <= 0xDFFF) {
                    if (cp >= 0xDC00 || p->len - p->pos < 6 || memcmp(p->s + p->pos, "\\u", 2)) {
                        free(buf);
                        return NULL;
                    }
                    p->pos += 2;
                    uint32_t low;
                    if (!jp_code_unit(p, &low) || low < 0xDC00 || low > 0xDFFF) { free(buf); return NULL; }
                    cp = 0x10000 + ((cp - 0xD800) << 10) + low - 0xDC00;
                    buf[len++] = (char)(0xF0 | (cp >> 18));
                    buf[len++] = (char)(0x80 | ((cp >> 12) & 0x3F));
                    buf[len++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    buf[len++] = (char)(0x80 | (cp & 0x3F));
                } else if (cp < 0x80) {
                    buf[len++] = (char)cp;
                } else if (cp < 0x800) {
                    buf[len++] = (char)(0xC0 | (cp >> 6));
                    buf[len++] = (char)(0x80 | (cp & 0x3F));
                } else {
                    buf[len++] = (char)(0xE0 | (cp >> 12));
                    buf[len++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    buf[len++] = (char)(0x80 | (cp & 0x3F));
                }
            } else { free(buf); return NULL; }
        } else {
            buf[len++] = (char)c;
        }
    }
    if (p->pos >= p->len || p->s[p->pos] != '"') { free(buf); return NULL; }
    p->pos++;
    r2_str *res = r2_str_new(p->vm, buf, (uint32_t)len);
    free(buf);
    return res;
}

static bool jp_value(json_p_t *p, r2_val *out);

static bool jp_array(json_p_t *p, r2_val *out) {
    p->pos++; /* '[' */
    r2_list *l = r2_list_new(p->vm, 4);
    if (!l) return false;
    r2_gc_push(p->vm, R2_VOBJ(R2_LIST, l));
    jp_ws(p);
    if (p->pos < p->len && p->s[p->pos] == ']') {
        p->pos++;
        r2_gc_pop(p->vm, 1);
        *out = R2_VOBJ(R2_LIST, l);
        return true;
    }
    for (;;) {
        r2_val elem;
        if (!jp_value(p, &elem)) { r2_gc_pop(p->vm, 1); return false; }
        r2_list_push(p->vm, l, elem);
        if (p->vm->has_error) { r2_gc_pop(p->vm, 1); return false; }
        jp_ws(p);
        if (p->pos < p->len && p->s[p->pos] == ',') {
            p->pos++;
            continue;
        }
        if (p->pos < p->len && p->s[p->pos] == ']') {
            p->pos++;
            r2_gc_pop(p->vm, 1);
            *out = R2_VOBJ(R2_LIST, l);
            return true;
        }
        r2_gc_pop(p->vm, 1);
        return false;
    }
}

static bool jp_object(json_p_t *p, r2_val *out) {
    p->pos++; /* '{' */
    r2_map *m = r2_map_new(p->vm);
    if (!m) return false;
    r2_gc_push(p->vm, R2_VOBJ(R2_MAP, m));
    jp_ws(p);
    if (p->pos < p->len && p->s[p->pos] == '}') {
        p->pos++;
        r2_gc_pop(p->vm, 1);
        *out = R2_VOBJ(R2_MAP, m);
        return true;
    }
    for (;;) {
        jp_ws(p);
        r2_str *k = jp_string(p);
        if (!k) { r2_gc_pop(p->vm, 1); return false; }
        r2_gc_push(p->vm, R2_VOBJ(R2_STR, k));
        jp_ws(p);
        if (p->pos >= p->len || p->s[p->pos] != ':') { r2_gc_pop(p->vm, 2); return false; }
        p->pos++;
        r2_val v;
        if (!jp_value(p, &v)) { r2_gc_pop(p->vm, 2); return false; }
        r2_map_set(p->vm, m, k, v);
        r2_gc_pop(p->vm, 1); /* pop key */
        if (p->vm->has_error) { r2_gc_pop(p->vm, 1); return false; }
        jp_ws(p);
        if (p->pos < p->len && p->s[p->pos] == ',') {
            p->pos++;
            continue;
        }
        if (p->pos < p->len && p->s[p->pos] == '}') {
            p->pos++;
            r2_gc_pop(p->vm, 1);
            *out = R2_VOBJ(R2_MAP, m);
            return true;
        }
        r2_gc_pop(p->vm, 1);
        return false;
    }
}

static bool jp_number(json_p_t *p, r2_val *out) {
    size_t start = p->pos;
    bool is_float = false;
    if (p->pos < p->len && p->s[p->pos] == '-') p->pos++;
    if (p->pos >= p->len || p->s[p->pos] < '0' || p->s[p->pos] > '9') return false;
    while (p->pos < p->len && p->s[p->pos] >= '0' && p->s[p->pos] <= '9') p->pos++;
    if (p->pos < p->len && p->s[p->pos] == '.') {
        is_float = true;
        p->pos++;
        if (p->pos >= p->len || p->s[p->pos] < '0' || p->s[p->pos] > '9') return false;
        while (p->pos < p->len && p->s[p->pos] >= '0' && p->s[p->pos] <= '9') p->pos++;
    }
    if (p->pos < p->len && (p->s[p->pos] == 'e' || p->s[p->pos] == 'E')) {
        is_float = true;
        p->pos++;
        if (p->pos < p->len && (p->s[p->pos] == '+' || p->s[p->pos] == '-')) p->pos++;
        if (p->pos >= p->len || p->s[p->pos] < '0' || p->s[p->pos] > '9') return false;
        while (p->pos < p->len && p->s[p->pos] >= '0' && p->s[p->pos] <= '9') p->pos++;
    }
    char tmp[128];
    size_t n = p->pos - start;
    if (n >= sizeof(tmp)) return false;
    memcpy(tmp, p->s + start, n);
    tmp[n] = '\0';
    if (!is_float) {
        long long iv = strtoll(tmp, NULL, 10);
        if (iv >= -2147483648ll && iv <= 2147483647ll) {
            *out = R2_VINT((int32_t)iv);
            return true;
        }
    }
    *out = R2_VFLT(strtof(tmp, NULL));
    return true;
}

static bool jp_value(json_p_t *p, r2_val *out) {
    if (++p->depth > 64) return false;
    jp_ws(p);
    bool ok = false;
    if (p->pos < p->len) {
        char c = p->s[p->pos];
        if (c == '"') {
            r2_str *s = jp_string(p);
            if (s) { *out = R2_VOBJ(R2_STR, s); ok = true; }
        } else if (c == '[') {
            ok = jp_array(p, out);
        } else if (c == '{') {
            ok = jp_object(p, out);
        } else if (c == 't' && p->pos + 4 <= p->len && memcmp(p->s + p->pos, "true", 4) == 0) {
            p->pos += 4;
            *out = R2_VBOOL(1);
            ok = true;
        } else if (c == 'f' && p->pos + 5 <= p->len && memcmp(p->s + p->pos, "false", 5) == 0) {
            p->pos += 5;
            *out = R2_VBOOL(0);
            ok = true;
        } else if (c == 'n' && p->pos + 4 <= p->len && memcmp(p->s + p->pos, "null", 4) == 0) {
            p->pos += 4;
            *out = R2_VNIL();
            ok = true;
        } else if (c == '-' || (c >= '0' && c <= '9')) {
            ok = jp_number(p, out);
        }
    }
    p->depth--;
    return ok;
}

bool r2_json_parse_str(r2_vm *vm, const char *src, size_t len, r2_val *out) {
    json_p_t p = {vm, src, len, 0, 0};
    if (!jp_value(&p, out)) return false;
    jp_ws(&p);
    return p.pos == p.len;
}

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
    bool err;
} jbuf_t;

static void jb_put(jbuf_t *b, const char *s, size_t n) {
    if (b->err || n == 0) return;
    if (b->len + n + 1 > b->cap) {
        size_t ncap = b->cap ? b->cap * 2 : 256;
        while (ncap < b->len + n + 1) ncap *= 2;
        char *nb = (char *)realloc(b->buf, ncap);
        if (!nb) { b->err = true; return; }
        b->buf = nb;
        b->cap = ncap;
    }
    memcpy(b->buf + b->len, s, n);
    b->len += n;
}

static void jb_cstr(jbuf_t *b, const char *s) { jb_put(b, s, strlen(s)); }

static void jb_str(jbuf_t *b, const char *s, uint32_t len) {
    jb_put(b, "\"", 1);
    for (uint32_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"') jb_put(b, "\\\"", 2);
        else if (c == '\\') jb_put(b, "\\\\", 2);
        else if (c == '\n') jb_put(b, "\\n", 2);
        else if (c == '\r') jb_put(b, "\\r", 2);
        else if (c == '\t') jb_put(b, "\\t", 2);
        else if (c < 0x20) {
            char esc[8];
            snprintf(esc, sizeof(esc), "\\u%04x", (unsigned)c);
            jb_put(b, esc, 6);
        } else {
            char ch = (char)c;
            jb_put(b, &ch, 1);
        }
    }
    jb_put(b, "\"", 1);
}

static void jb_val(jbuf_t *b, r2_val v, int depth) {
    if (depth > 32) { b->err = true; return; }
    char num[64];
    switch (v.type) {
        case R2_NIL:   jb_cstr(b, "null"); break;
        case R2_BOOL:  jb_cstr(b, v.i ? "true" : "false"); break;
        case R2_INT:
            snprintf(num, sizeof(num), "%d", (int)v.i);
            jb_cstr(b, num);
            break;
        case R2_FLOAT:
            if (isnan(v.f) || isinf(v.f)) jb_cstr(b, "null");
            else {
                snprintf(num, sizeof(num), "%.7g", (double)v.f);
                jb_cstr(b, num);
            }
            break;
        case R2_VEC2:
        case R2_VEC3:
        case R2_VEC4: {
            int d = v.type == R2_VEC2 ? 2 : v.type == R2_VEC3 ? 3 : 4;
            jb_put(b, "[", 1);
            for (int i = 0; i < d; i++) {
                if (i) jb_put(b, ",", 1);
                jb_val(b, R2_VFLT(v.v[i]), depth + 1);
            }
            jb_put(b, "]", 1);
            break;
        }
        case R2_STR: {
            r2_str *s = (r2_str *)v.obj;
            jb_str(b, s->data, s->len);
            break;
        }
        case R2_LIST: {
            r2_list *l = (r2_list *)v.obj;
            jb_put(b, "[", 1);
            for (uint32_t i = 0; i < l->len; i++) {
                if (i) jb_put(b, ",", 1);
                jb_val(b, l->items[i], depth + 1);
            }
            jb_put(b, "]", 1);
            break;
        }
        case R2_MAP: {
            r2_map *m = (r2_map *)v.obj;
            jb_put(b, "{", 1);
            bool first = true;
            for (uint32_t i = 0; i < m->cap; i++) {
                r2_str *k = m->entries[i].key;
                if (!k || k == R2_MAP_TOMBSTONE) continue;
                if (!first) jb_put(b, ",", 1);
                first = false;
                jb_str(b, k->data, k->len);
                jb_put(b, ":", 1);
                jb_val(b, m->entries[i].val, depth + 1);
            }
            jb_put(b, "}", 1);
            break;
        }
        default:
            jb_cstr(b, "null");
            break;
    }
}

r2_str *r2_json_encode_val(r2_vm *vm, r2_val v) {
    jbuf_t b = {0};
    jb_val(&b, v, 0);
    if (b.err) {
        free(b.buf);
        r2_error(vm, "json_encode(): encoding failed");
        return NULL;
    }
    r2_str *res = r2_str_new(vm, b.buf ? b.buf : "", (uint32_t)b.len);
    free(b.buf);
    return res;
}

static r2_val b_json_parse(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_STR, "json_parse")) return R2_VNIL();
    r2_str *s = (r2_str *)argv[0].obj;
    r2_val out = R2_VNIL();
    if (!r2_json_parse_str(vm, s->data, s->len, &out)) return R2_VNIL();
    return out;
}

static r2_val b_json_encode(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    r2_str *s = r2_json_encode_val(vm, argv[0]);
    return s ? R2_VOBJ(R2_STR, s) : R2_VNIL();
}

/* ---- File I/O Builtins ---- */

static bool valid_path_str(const r2_str *s) {
    return s && s->len > 0 && memchr(s->data, '\0', s->len) == NULL;
}

static r2_val b_read_file(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_STR, "read_file")) return R2_VNIL();
    r2_str *path = (r2_str *)argv[0].obj;
    if (!valid_path_str(path)) return R2_VNIL();
    size_t len = 0;
    uint8_t *data = r2_read_asset_or_file(vm, path->data, &len);
    if (!data) return R2_VNIL();
    r2_str *s = r2_str_new(vm, (const char *)data, (uint32_t)len);
    free(data);
    return s ? R2_VOBJ(R2_STR, s) : R2_VNIL();
}

static r2_val b_write_file(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_STR, "write_file") ||
        !expect_type(vm, argv[1], R2_STR, "write_file")) return R2_VNIL();
    r2_str *path = (r2_str *)argv[0].obj;
    r2_str *content = (r2_str *)argv[1].obj;
    char resolved[600];
    if (!valid_path_str(path) || !r2_resolve_path(vm, path->data, resolved, sizeof(resolved))) {
        return R2_VBOOL(0);
    }
    FILE *f = fopen(resolved, "wb");
    if (!f) return R2_VBOOL(0);
    size_t n = content->len ? fwrite(content->data, 1, content->len, f) : 0;
    bool ok = fclose(f) == 0 && n == content->len;
    return R2_VBOOL(ok);
}

static r2_val b_file_exists(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_STR, "file_exists")) return R2_VNIL();
    r2_str *path = (r2_str *)argv[0].obj;
    if (!valid_path_str(path)) return R2_VBOOL(0);
    if (r2_bundle_find_asset(&vm->assets, path->data, NULL)) return R2_VBOOL(1);
    char resolved[600];
    if (!r2_resolve_path(vm, path->data, resolved, sizeof(resolved))) return R2_VBOOL(0);
    struct stat st;
    return R2_VBOOL(stat(resolved, &st) == 0);
}

static r2_val b_file_list(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_STR, "file_list")) return R2_VNIL();
    r2_str *path = (r2_str *)argv[0].obj;
    char resolved[600];
    if (!valid_path_str(path) || !r2_resolve_path(vm, path->data, resolved, sizeof(resolved))) {
        return R2_VNIL();
    }
    DIR *d = opendir(resolved);
    if (!d) return R2_VNIL();
    r2_list *l = r2_list_new(vm, 8);
    if (!l) { closedir(d); return R2_VNIL(); }
    r2_gc_push(vm, R2_VOBJ(R2_LIST, l));
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        r2_str *nm = r2_str_from_cstr(vm, ent->d_name);
        if (!nm) break;
        r2_list_push(vm, l, R2_VOBJ(R2_STR, nm));
    }
    closedir(d);
    r2_gc_pop(vm, 1);
    return R2_VOBJ(R2_LIST, l);
}

static r2_val b_file_delete(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_STR, "file_delete")) return R2_VNIL();
    r2_str *path = (r2_str *)argv[0].obj;
    char resolved[600];
    if (!valid_path_str(path) || !r2_resolve_path(vm, path->data, resolved, sizeof(resolved))) {
        return R2_VBOOL(0);
    }
    return R2_VBOOL(unlink(resolved) == 0);
}

/* ---- TCP Networking Builtins ---- */

#ifndef RABBIT2_HOST_TEST
static struct {
    bool used;
    int handle;
    uint32_t gen;
} r2_socks[USER_NET_HANDLE_MAX];

static int sock_slot_from_handle(int32_t h) {
    if (r2_handle_kind(h) != R2_HANDLE_SOCKET) return -1;
    uint32_t slot = r2_handle_slot(h);
    if (slot >= USER_NET_HANDLE_MAX || !r2_socks[slot].used ||
        r2_socks[slot].gen != r2_handle_gen(h)) return -1;
    return (int)slot;
}

static void close_all_sockets(void) {
    for (unsigned i = 0; i < USER_NET_HANDLE_MAX; i++) {
        if (r2_socks[i].used) {
            if (r2_socks[i].handle >= 0) (void)sos2_net_close(r2_socks[i].handle);
            r2_socks[i].used = false;
            r2_socks[i].handle = -1;
        }
    }
}

static r2_val b_net_open(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_STR, "net_open") ||
        !expect_type(vm, argv[1], R2_INT, "net_open")) return R2_VNIL();
    r2_str *host = (r2_str *)argv[0].obj;
    int32_t port = argv[1].i;
    if (port <= 0 || port > 65535) return R2_VNIL();
    int slot = -1;
    for (unsigned i = 0; i < USER_NET_HANDLE_MAX; i++) {
        if (!r2_socks[i].used) { slot = (int)i; break; }
    }
    if (slot < 0) return R2_VNIL();
    int h = sos2_net_open(host->data, (unsigned)port);
    if (h < 0) return R2_VNIL();
    r2_socks[slot].used = true;
    r2_socks[slot].handle = h;
    r2_socks[slot].gen = (r2_socks[slot].gen % 4095u) + 1u;
    return R2_VINT(r2_handle_make(R2_HANDLE_SOCKET, r2_socks[slot].gen, (uint32_t)slot));
}

static r2_val b_net_status(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_INT, "net_status")) return R2_VNIL();
    int slot = sock_slot_from_handle(argv[0].i);
    const char *label = "closed";
    if (slot >= 0) {
        struct user_net_status st;
        if (sos2_net_status(r2_socks[slot].handle, &st) != 0 || st.state == USER_NET_FAILED) {
            label = "failed";
        } else {
            label = st.state == USER_NET_CONNECTED ? "connected" : "connecting";
        }
    }
    r2_str *s = r2_str_from_cstr(vm, label);
    return s ? R2_VOBJ(R2_STR, s) : R2_VNIL();
}

static r2_val b_net_send(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_INT, "net_send") ||
        !expect_type(vm, argv[1], R2_STR, "net_send")) return R2_VNIL();
    int slot = sock_slot_from_handle(argv[0].i);
    if (slot < 0) return R2_VINT(-1);
    r2_str *s = (r2_str *)argv[1].obj;
    if (s->len == 0) return R2_VINT(0);
    size_t chunk = s->len > USER_NET_IO_MAX ? USER_NET_IO_MAX : s->len;
    int n = sos2_net_write(r2_socks[slot].handle, s->data, chunk);
    if (n == -EAGAIN) return R2_VINT(0);
    return R2_VINT(n < 0 ? -1 : n);
}

static r2_val b_net_recv(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_INT, "net_recv")) return R2_VNIL();
    int slot = sock_slot_from_handle(argv[0].i);
    if (slot < 0) return R2_VNIL();
    char buf[4096];
    int n = sos2_net_read(r2_socks[slot].handle, buf, sizeof(buf));
    if (n == -EAGAIN) {
        r2_str *e = r2_str_new(vm, "", 0);
        return e ? R2_VOBJ(R2_STR, e) : R2_VNIL();
    }
    if (n <= 0) return R2_VNIL();
    r2_str *s = r2_str_new(vm, buf, (uint32_t)n);
    return s ? R2_VOBJ(R2_STR, s) : R2_VNIL();
}

static r2_val b_net_close(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (!expect_type(vm, argv[0], R2_INT, "net_close")) return R2_VNIL();
    int slot = sock_slot_from_handle(argv[0].i);
    if (slot < 0) return R2_VBOOL(0);
    (void)sos2_net_close(r2_socks[slot].handle);
    r2_socks[slot].used = false;
    r2_socks[slot].handle = -1;
    return R2_VBOOL(1);
}
#else
static r2_val b_net_open(r2_vm *vm, int argc, r2_val *argv)   { (void)vm; (void)argc; (void)argv; return R2_VNIL(); }
static r2_val b_net_status(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc; (void)argv;
    r2_str *s = r2_str_from_cstr(vm, "closed");
    return s ? R2_VOBJ(R2_STR, s) : R2_VNIL();
}
static r2_val b_net_send(r2_vm *vm, int argc, r2_val *argv)   { (void)vm; (void)argc; (void)argv; return R2_VINT(-1); }
static r2_val b_net_recv(r2_vm *vm, int argc, r2_val *argv)   { (void)vm; (void)argc; (void)argv; return R2_VNIL(); }
static r2_val b_net_close(r2_vm *vm, int argc, r2_val *argv)  { (void)vm; (void)argc; (void)argv; return R2_VBOOL(0); }
#endif

static r2_val b_unavailable(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc; (void)argv;
    r2_error(vm, "graphics/audio unavailable in prompt; build as an app");
    return R2_VNIL();
}

/* ---- Canonical Builtin Table (identical indices in Shell and rabbit2.runtime!) ---- */

void r2_register_builtins(r2_vm *vm, bool with_runtime) {
    (void)with_runtime;
    static const r2_builtin_def core_defs[] = {
        {"type",        b_type,        1},
        {"int",         b_int,         1},
        {"float",       b_float,       1},
        {"str",         b_str,         1},
        {"len",         b_len,         1},
        {"print",       b_print,       1},
        {"input",       b_input,       0},
        {"ticks",       b_ticks,       0},
        {"sleep",       b_sleep,       1},
        {"list",        b_list,        2},
        {"push",        b_push,        2},
        {"pop",         b_pop,         1},
        {"remove",      b_remove,      2},
        {"keys",        b_keys,        1},
        {"has",         b_has,         2},
        {"del",         b_del,         2},
        {"byte",        b_byte,        2},
        {"chr",         b_chr,         1},
        {"substr",      b_substr,      3},
        {"sin",         b_sin,         1},
        {"cos",         b_cos,         1},
        {"tan",         b_tan,         1},
        {"asin",        b_asin,        1},
        {"acos",        b_acos,        1},
        {"atan2",       b_atan2,       2},
        {"sqrt",        b_sqrt,        1},
        {"pow",         b_pow,         2},
        {"abs",         b_abs,         1},
        {"floor",       b_floor,       1},
        {"ceil",        b_ceil,        1},
        {"min",         b_min,         2},
        {"max",         b_max,         2},
        {"clamp",       b_clamp,       3},
        {"lerp",        b_lerp,        3},
        {"rand_seed",   b_rand_seed,   1},
        {"rand_int",    b_rand_int,    2},
        {"rand_float",  b_rand_float,  0},
        {"vec2",        b_vec2,        2},
        {"vec3",        b_vec3,        3},
        {"vec4",        b_vec4,        4},
        {"dot",         b_dot,         2},
        {"cross",       b_cross,       2},
        {"vlen",        b_vlen,        1},
        {"norm",        b_norm,        1},
        {"dist",        b_dist,        2},
        {"reflect",     b_reflect,     2},
        {"quat_euler",  b_quat_euler,  1},
        {"quat_axis",   b_quat_axis,   2},
        {"quat_mul",    b_quat_mul,    2},
        {"quat_slerp",  b_quat_slerp,  3},
        {"quat_rotate", b_quat_rotate, 2},
        {"json_parse",  b_json_parse,  1},
        {"json_encode", b_json_encode, 1},
        {"read_file",   b_read_file,   1},
        {"write_file",  b_write_file,  2},
        {"file_exists", b_file_exists, 1},
        {"file_list",   b_file_list,   1},
        {"file_delete", b_file_delete, 1},
        {"net_open",    b_net_open,    2},
        {"net_status",  b_net_status,  1},
        {"net_send",    b_net_send,    2},
        {"net_recv",    b_net_recv,    1},
        {"net_close",   b_net_close,   1},
    };

#ifdef RABBIT2_RUNTIME
#define RT(fn) fn
#else
#define RT(fn) b_unavailable
#endif

    static const r2_builtin_def runtime_defs[] = {
        /* Frame & input */
        {"frame",               RT(r2_b_frame),               0},
        {"screen_size",         RT(r2_b_screen_size),         0},
        {"key_down",            RT(r2_b_key_down),            1},
        {"key_pressed",         RT(r2_b_key_pressed),         1},
        {"key_released",        RT(r2_b_key_released),        1},
        {"input_text",          RT(r2_b_input_text),          0},
        {"keyboard_show",       RT(r2_b_keyboard_show),       1},
        {"clipboard_get",       RT(r2_b_clipboard_get),       0},
        {"clipboard_set",       RT(r2_b_clipboard_set),       1},
        {"haptic",              RT(r2_b_haptic),              0},
        {"pointer",             RT(r2_b_pointer),             0},
        {"touches",             RT(r2_b_touches),             0},
        {"pad_connected",       RT(r2_b_pad_connected),       1},
        {"pad_axis",            RT(r2_b_pad_axis),            2},
        {"pad_down",            RT(r2_b_pad_down),            2},
        {"pad_pressed",         RT(r2_b_pad_pressed),         2},
        /* 7 raw 2D primitives + images */
        {"draw_rect",           RT(r2_b_draw_rect),           5},
        {"draw_line",           RT(r2_b_draw_line),           5},
        {"draw_tri",            RT(r2_b_draw_tri),            7},
        {"draw_image",          RT(r2_b_draw_image),         10},
        {"draw_text",           RT(r2_b_draw_text),           5},
        {"text_width",          RT(r2_b_text_width),          2},
        {"draw_clip",           RT(r2_b_draw_clip),          -1},
        {"load_image",          RT(r2_b_load_image),          1},
        {"image_size",          RT(r2_b_image_size),          1},
        {"free_image",          RT(r2_b_free_image),          1},
        /* Audio */
        {"load_sound",          RT(r2_b_load_sound),          1},
        {"sound_from_pcm",      RT(r2_b_sound_from_pcm),      1},
        {"free_sound",          RT(r2_b_free_sound),          1},
        {"audio_play",          RT(r2_b_audio_play),          3},
        {"audio_stop",          RT(r2_b_audio_stop),          1},
        {"audio_volume",        RT(r2_b_audio_volume),        2},
        {"audio_playing",       RT(r2_b_audio_playing),       1},
        /* Immediate 3D + animated .glb */
        {"g3d_begin",           RT(r2_b_g3d_begin),           6},
        {"g3d_begin_ortho",     RT(r2_b_g3d_begin_ortho),     6},
        {"g3d_end",             RT(r2_b_g3d_end),             0},
        {"g3d_light",           RT(r2_b_g3d_light),           3},
        {"g3d_fog",             RT(r2_b_g3d_fog),             3},
        {"g3d_push",            RT(r2_b_g3d_push),            0},
        {"g3d_pop",             RT(r2_b_g3d_pop),             0},
        {"g3d_transform",       RT(r2_b_g3d_transform),       3},
        {"g3d_mesh",            RT(r2_b_g3d_mesh),            4},
        {"free_mesh",           RT(r2_b_free_mesh),           1},
        {"mesh_bounds",         RT(r2_b_mesh_bounds),         1},
        {"g3d_draw",            RT(r2_b_g3d_draw),            3},
        {"load_model",          RT(r2_b_load_model),          1},
        {"free_model",          RT(r2_b_free_model),          1},
        {"model_set_tex",       RT(r2_b_model_set_tex),       3},
        {"model_anims",         RT(r2_b_model_anims),         1},
        {"model_anim_len",      RT(r2_b_model_anim_len),      2},
        {"model_bounds",        RT(r2_b_model_bounds),        1},
        {"model_node_xform",    RT(r2_b_model_node_xform),    4},
        {"g3d_draw_model",      RT(r2_b_g3d_draw_model),      3},
        {"g3d_draw_anim",       RT(r2_b_g3d_draw_anim),       5},
        {"g3d_draw_anim_blend", RT(r2_b_g3d_draw_anim_blend), 8},
        {"g3d_project",         RT(r2_b_g3d_project),         1},
        {"g3d_ray",             RT(r2_b_g3d_ray),             2},
    };
#undef RT

    vm->gc_paused++;
    for (size_t i = 0; i < sizeof(core_defs) / sizeof(core_defs[0]); i++) {
        r2_str *nm = r2_str_from_cstr(vm, core_defs[i].name);
        r2_native *nat = r2_native_new(vm, core_defs[i].name, core_defs[i].fn, core_defs[i].arity);
        r2_add_global(vm, nm, R2_VOBJ(R2_FN, nat));
    }
    for (size_t i = 0; i < sizeof(runtime_defs) / sizeof(runtime_defs[0]); i++) {
        r2_str *nm = r2_str_from_cstr(vm, runtime_defs[i].name);
        r2_native_fn fn = with_runtime ? runtime_defs[i].fn : b_unavailable;
        int8_t arity = with_runtime ? runtime_defs[i].arity : -1;
        r2_native *nat = r2_native_new(vm, runtime_defs[i].name, fn, arity);
        r2_add_global(vm, nm, R2_VOBJ(R2_FN, nat));
    }
    vm->builtin_count = vm->global_count;
    vm->gc_paused--;
}

/* ---- SOS2 Shell REPL & Build Entry Points ---- */

#ifndef RABBIT2_HOST_TEST

static void term_print_cb(void *ctx, const char *data, size_t len) {
    (void)ctx;
    for (size_t i = 0; i < len; i++) {
        term_putchar(data[i] ? data[i] : ' ');
    }
}

static int term_input_cb(void *ctx, char *buf, size_t cap) {
    (void)ctx;
    size_t i = 0;
    for (;;) {
        int c = term_getchar();
        if (c == TERM_KEY_CTRL_C) {
            term_putchar('\n');
            return -1;
        }
        if (c == '\n' || c == '\r') break;
        if (c == '\b' || c == TERM_KEY_BACKSPACE) {
            if (i > 0) {
                i--;
                term_putchar('\b');
            }
        } else if (c >= 32 && c < 127) {
            if (i + 1 < cap) {
                buf[i++] = (char)c;
                term_putchar((char)c);
            }
        }
    }
    buf[i] = '\0';
    term_putchar('\n');
    return (int)i;
}

static int term_poll_cb(void *ctx) {
    (void)ctx;
    term_poll();
    return term_stop != 0;
}

/* Recheck the whole editable submission on Enter. Recall and cursor edits
 * can change a quote, comment or opening bracket on an earlier line. */
static bool repl_complete(const char *buf, size_t len) {
    size_t first = strspn(buf, " \t");
    if (buf[first] == ':') return true;

    int depth = 0;
    bool quoted = false, escaped = false, comment = false, blank = true;
    char last = 0;
    for (size_t i = 0; i < len; ++i) {
        char ch = buf[i];
        if (ch == '\n') {
            blank = true;
            comment = escaped = false;
            continue;
        }
        if (ch != ' ' && ch != '\t') blank = false;
        if (comment) continue;
        if (quoted) {
            if (escaped) escaped = false;
            else if (ch == '\\') escaped = true;
            else if (ch == '"') quoted = false;
            continue;
        }
        if (ch == '#') { comment = true; continue; }
        if (ch == ' ' || ch == '\t') continue;
        last = ch;
        if (ch == '"') quoted = true;
        else if (ch == '(' || ch == '[' || ch == '{') ++depth;
        else if ((ch == ')' || ch == ']' || ch == '}') && depth) --depth;
    }
    return !quoted && !depth && (blank || last == ';');
}

int rabbit2_prompt(const char *directory) {
    char *sub = (char *)malloc(32768);
    if (!sub) {
        term_print("Out of memory\n");
        return 1;
    }
    r2_vm vm;
    r2_vm_init(&vm);
    r2_register_builtins(&vm, false);
    vm.file_root = directory;
    vm.print_fn = term_print_cb;
    vm.input_fn = term_input_cb;
    vm.poll_fn = term_poll_cb;

    term_print("Submit with ; or a blank line. Exit with :quit.\n");
    struct term_history history = {0};
    struct term_line input = {.prompt = "rabbit2> ", .history = &history, .complete = repl_complete};
    for (;;) {
        int len = term_readline(&input, sub, 32768);
        if (len == TERM_LINE_EOF) break;
        if (len == TERM_LINE_FULL) term_print("Input too long; submission discarded\n");
        if (len <= 0) continue;
        char *start = sub + strspn(sub, " \t");
        if (*start == ':') {
            while (len && (sub[len - 1] == ' ' || sub[len - 1] == '\t')) sub[--len] = 0;
            if (!strcmp(start, ":quit")) break;
            term_print("Unknown command. Type :quit to return to Shell.\n");
            continue;
        }
        if (!*start) continue;
        r2_clear_error(&vm);
        r2_closure *cl = r2_compile_source(&vm, sub, (size_t)len, "<prompt>", directory, true);
        if (!cl || vm.has_error) {
            term_print("error: ");
            term_print(vm.error);
            term_putchar('\n');
            continue;
        }
        term_run(1);
        r2_val out = R2_VNIL();
        bool ok = r2_vm_run_closure(&vm, cl, &out);
        term_run(0);
        if (!ok || vm.has_error) {
            term_print("error: ");
            term_print(vm.error);
            term_putchar('\n');
            if (vm.trace[0]) term_print(vm.trace);
        }
    }
    term_history_clear(&history);
    close_all_sockets();
    r2_vm_free(&vm);
    free(sub);
    return 0;
}

#endif /* !RABBIT2_HOST_TEST */
