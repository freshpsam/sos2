/* What an app in Rabbit2 runs with: the surface and the 2D primitives, input,
 * sound, and the program's start and end. The kernel takes back what is left
 * open: one process runs one app. */
#include "rabbit2.h"
#include "internal.h"
#include "runtime/console.h"
#include <math.h>
#include <sos2.h>
#include <sos2/graphics.h>
#include <sos2/system.h>
#include <sos2/terminal.h>
#include <sos2/us_keys.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define R2_KEY_MAX 256u
#define STREAMS 8

typedef struct {
    int32_t handle;
    uint32_t frames;
    int16_t *pcm; /* 48 kHz stereo */
} sound_t;

typedef struct {
    int32_t handle;
    int out;
    int32_t sound;
    uint32_t at;
    bool loop;
} stream_t;

typedef struct {
    int32_t x0, y0, x1, y1;
} box_t;

typedef struct {
    bool active, began, ended;
    float x, y;
} touch_t;

enum { KEY_DOWN, KEY_PRESSED, KEY_RELEASED };

struct framebuffer r2_surface;
static r2_image images[256];
static sound_t sounds[128];
static stream_t streams[STREAMS];
static box_t clip;

static struct {
    bool term_started, term_printed, multitouch, shown;
    uint32_t visible_rows;
    uint64_t last_frame;
    bool keys[3][R2_KEY_MAX]; /* what is down, and what changed since the last frame */
    char typed[127];
    uint32_t typed_len;
    float x, y, wheel;
    bool down, pressed, released;
    touch_t touches[USER_TOUCH_CONTACT_MAX];
} app;

static void audio_pump(void);

/* ---- Handles ---- */

void *r2_slot_new(void *table, size_t size, uint32_t count) {
    static uint32_t serial;
    for (uint32_t i = 0; i < count; i++) {
        int32_t *handle = (int32_t *)((char *)table + i * size);
        if (*handle) continue;
        memset(handle, 0, size);
        serial = serial % 0x7FFFFF + 1;
        *handle = (int32_t)(serial << 8 | i);
        return handle;
    }
    return NULL;
}

void *r2_slot_get(void *table, size_t size, uint32_t count, int32_t handle) {
    int32_t *slot = (int32_t *)((char *)table + (uint32_t)handle % 256 % count * size);
    return handle && *slot == handle ? slot : NULL;
}

/* ---- Print, input and Ctrl-C ---- */

static void start_terminal(void) {
    if (!app.term_started) term_start();
    app.term_started = true;
}

static void app_print(const char *data, size_t len) {
    if (sos2_console_testing) {
        sos2_terminal_write(data, len);
    } else if (!r2_surface.pixels) { /* silent with graphics */
        start_terminal();
        app.term_printed = true;
        r2_term_print(data, len);
    }
}

static int app_input(char *buf, size_t cap) {
    if (sos2_console_testing) {
        size_t n = 0;
        int c;
        while ((c = term_getchar()) != TERM_KEY_CTRL_D && c != '\n') {
            if (c != '\r' && n + 1 < cap) buf[n++] = (char)c;
        }
        return (int)n;
    }
    if (r2_surface.pixels) return 0;
    start_terminal();
    app.term_printed = false;
    return r2_term_input(buf, cap);
}

static bool app_poll(void) {
    return app.term_started && !r2_surface.pixels && r2_term_poll();
}

/* ---- The surface and its events ---- */

static void clip_nothing(void) {
    clip = (box_t){0, 0, (int32_t)r2_surface.width, (int32_t)r2_surface.height};
}

bool r2_open_surface(r2_vm *vm) {
    if (r2_surface.pixels) return true;
    uint32_t w = sos2_surface_width(), h = sos2_surface_height();
    if (!w || !h) return r2_error(vm, "no display surface available");
    uint32_t *pixels = (uint32_t *)calloc((size_t)w * h, sizeof(uint32_t));
    if (!pixels) return r2_error(vm, "out of memory allocating surface");
    r2_surface = gfx_surface(pixels, w, h, USER_SURFACE_HEIGHT);
    app.visible_rows = USER_SURFACE_HEIGHT;
    clip_nothing();
    app.last_frame = sos2_clock(USER_CLOCK_MONOTONIC);
    (void)sos2_surface_keyboard(0);
    return true;
}

static void take_key(const struct user_event *ev) {
    bool down = ev->flags & USER_EVENT_DOWN;
    if (ev->code < R2_KEY_MAX && !(down && ev->flags & USER_EVENT_REPEAT)) {
        bool *was = &app.keys[KEY_DOWN][ev->code];
        if (*was != down) app.keys[down ? KEY_PRESSED : KEY_RELEASED][ev->code] = true;
        *was = down;
    }
    if (!down || ev->modifiers & (USER_KEY_CTRL | USER_KEY_ALT | USER_KEY_META)) return;
    char c = us_key_text(ev->code, ev->modifiers);
    if (c && app.typed_len < sizeof(app.typed)) app.typed[app.typed_len++] = c;
}

static void take_event(const struct user_event *ev) {
    switch (ev->type) {
        case USER_EVENT_SURFACE:
            app.visible_rows = (uint32_t)ev->y;
            break;
        case USER_EVENT_FOCUS: /* what is let go elsewhere is not reported here */
        case USER_EVENT_RESET:
            memset(app.keys[KEY_DOWN], 0, sizeof(app.keys[KEY_DOWN]));
            app.down = false;
            memset(app.touches, 0, sizeof(app.touches));
            break;
        case USER_EVENT_KEY:
            take_key(ev);
            break;
        case USER_EVENT_POINTER:
            app.x = (float)ev->x;
            app.y = (float)ev->y;
            if (ev->flags & USER_EVENT_CANCEL) {
                app.released |= app.down;
                app.down = false;
            } else if (ev->code) {
                app.down = ev->code == 1;
                app.pressed |= app.down;
                app.released |= !app.down;
            } else {
                app.down = ev->flags & USER_EVENT_DOWN;
            }
            break;
        case USER_EVENT_WHEEL:
            app.wheel += (float)ev->delta_y;
            break;
        case USER_EVENT_TOUCH: {
            if (ev->code >= USER_TOUCH_CONTACT_MAX) break;
            touch_t *t = &app.touches[ev->code];
            bool cancel = ev->flags & USER_EVENT_CANCEL, begin = ev->flags & USER_EVENT_TOUCH_BEGIN;
            t->x = (float)ev->x;
            t->y = (float)ev->y;
            t->active = true;
            t->began |= begin && !cancel;
            t->ended = cancel || !(begin || ev->flags & USER_EVENT_DOWN);
            break;
        }
    }
}

/* Take the events that come within this time. */
static int take_events(uint32_t wait_us) {
    struct user_event events[32];
    int n = sos2_event_read(events, 32, wait_us);
    for (int i = 0; i < n; i++) take_event(&events[i]);
    return n;
}

R2_BUILTIN(frame) {
    if (!r2_open_surface(vm)) return R2_VNIL();
    if (app.shown && app.visible_rows) (void)sos2_surface_present(r2_surface.pixels, NULL, NULL, 0);
    app.shown = true;
    audio_pump();

    /* What happened since the last frame is over. */
    memset(app.keys[KEY_PRESSED], 0, sizeof(app.keys[KEY_PRESSED]));
    memset(app.keys[KEY_RELEASED], 0, sizeof(app.keys[KEY_RELEASED]));
    app.typed_len = 0;
    app.pressed = app.released = false;
    app.wheel = 0.0f;
    for (touch_t *t = app.touches; t < app.touches + USER_TOUCH_CONTACT_MAX; t++) {
        if (t->ended) t->active = t->ended = false;
        t->began = false;
    }

    /* Frames are 1/60 s apart, and events are taken as they come. While the
     * app is not shown, time stands still. */
    uint64_t now = sos2_clock(USER_CLOCK_MONOTONIC), target = app.last_frame + 16667;
    for (;;) {
        uint32_t wait = now >= target ? 0 : target - now > 16667 ? 16667 : (uint32_t)(target - now);
        int n = take_events(app.visible_rows ? wait : USER_THREAD_WAIT_FOREVER);
        now = sos2_clock(USER_CLOCK_MONOTONIC);
        if (!app.visible_rows) app.last_frame = now;
        else if (n == 0 || now >= target) break;
    }
    while (take_events(0) > 0) {}
    audio_pump();

    float dt = (float)(now - app.last_frame) * 1e-6f;
    app.last_frame = now;
    clip_nothing();
    return R2_VFLT(dt > 0.1f ? 0.1f : dt);
}

/* ---- Input ---- */

R2_BUILTIN(screen_size) {
    if (!r2_open_surface(vm)) return R2_VNIL();
    return R2_VVEC2((float)r2_surface.columns, (float)app.visible_rows);
}

/* The code of a key by the character it types or by its name, or -1. A
 * name can mean two keys, the left and the right one. */
static int key_code(const char *name, int *other) {
    static const struct {
        const char *name;
        uint8_t code, other;
    } names[] = {
        {"shift", 42, 54}, {"ctrl", 29, 97}, {"alt", 56, 100},
        {"lshift", 42, 42}, {"rshift", 54, 54}, {"lctrl", 29, 29}, {"rctrl", 97, 97},
        {"lalt", 56, 56}, {"ralt", 100, 100}, {"esc", 1, 1}, {"escape", 1, 1},
        {"backspace", 14, 14}, {"tab", 15, 15}, {"enter", 28, 28}, {"return", 28, 28},
        {"space", 57, 57}, {"up", 103, 103}, {"down", 108, 108}, {"left", 105, 105},
        {"right", 106, 106}, {"home", 102, 102}, {"end", 107, 107}, {"pgup", 104, 104},
        {"pgdn", 109, 109}, {"delete", 111, 111}, {"f1", 59, 59}, {"f2", 60, 60},
        {"f3", 61, 61}, {"f4", 62, 62}, {"f5", 63, 63}, {"f6", 64, 64}, {"f7", 65, 65},
        {"f8", 66, 66}, {"f9", 67, 67}, {"f10", 68, 68}, {"f11", 87, 87}, {"f12", 88, 88},
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (strcmp(name, names[i].name) != 0) continue;
        *other = names[i].other;
        return names[i].code;
    }
    char c = name[0] >= 'A' && name[0] <= 'Z' ? (char)(name[0] - 'A' + 'a') : name[0];
    if (!c || name[1]) return -1;
    for (int code = 2; code <= 57; code++) {
        if (code == 55 || us_key_text((unsigned)code, 0) != c) continue; /* the number pad's * */
        *other = code;
        return code;
    }
    return -1;
}

static r2_val key_state(r2_vm *vm, r2_val key, int which) {
    int code = key.i, other = key.i;
    if (key.type == R2_STR) code = key_code(((r2_str *)key.obj)->data, &other);
    else if (key.type != R2_INT) return r2_fail(vm, "key code must be int or str");
    if (code < 0 || code >= (int)R2_KEY_MAX) return R2_VBOOL(0);
    return R2_VBOOL(app.keys[which][code] || app.keys[which][other]);
}

R2_BUILTIN(key_down) { return key_state(vm, argv[0], KEY_DOWN); }
R2_BUILTIN(key_pressed) { return key_state(vm, argv[0], KEY_PRESSED); }
R2_BUILTIN(key_released) { return key_state(vm, argv[0], KEY_RELEASED); }

R2_BUILTIN(input_text) {
    return r2_str_val(r2_str_new(vm, app.typed, app.typed_len));
}

R2_BUILTIN(keyboard_show) {
    (void)sos2_surface_keyboard(argv[0].i);
    return R2_VNIL();
}

R2_BUILTIN(clipboard_get) {
    static char text[65536];
    int n = sos2_clipboard_read(text, sizeof(text));
    if (n > (int)sizeof(text)) n = sizeof(text);
    return r2_str_val(r2_str_new(vm, text, n > 0 ? (uint32_t)n : 0));
}

R2_BUILTIN(clipboard_set) {
    const r2_str *s = (const r2_str *)argv[0].obj;
    return R2_VBOOL(sos2_clipboard_write(s->data, s->len) == 0);
}

R2_BUILTIN(haptic) {
    (void)sos2_haptic_tap();
    return R2_VNIL();
}

R2_BUILTIN(pointer) {
    return R2_MAP_OF(vm, {"x", R2_VFLT(app.x)}, {"y", R2_VFLT(app.y)}, {"down", R2_VBOOL(app.down)},
                     {"pressed", R2_VBOOL(app.pressed)}, {"released", R2_VBOOL(app.released)},
                     {"wheel", R2_VFLT(app.wheel)});
}

R2_BUILTIN(touches) {
    if (!app.multitouch) (void)sos2_surface_multitouch(1);
    app.multitouch = true;
    r2_list *l = r2_list_new(vm, 4);
    for (int i = 0; i < (int)USER_TOUCH_CONTACT_MAX && !vm->has_error; i++) {
        const touch_t *t = &app.touches[i];
        if (!t->active) continue;
        r2_val phase =
            r2_str_val(r2_str_from_cstr(vm, t->ended ? "end" : t->began ? "begin" : "move"));
        r2_list_push(vm, l, R2_MAP_OF(vm, {"id", R2_VINT(i)}, {"x", R2_VFLT(t->x)},
                                      {"y", R2_VFLT(t->y)}, {"phase", phase}));
    }
    return R2_VOBJ(R2_LIST, l);
}

/* ---- The seven 2D primitives ---- */

static inline uint32_t channel(float x) {
    return !(x > 0.0f) ? 0 : x >= 1.0f ? 255 : (uint32_t)(x * 255.0f + 0.5f);
}

/* A vec4 of red, green, blue and alpha as ARGB8888. */
static uint32_t color_of(const float *v) {
    return channel(v[3]) << 24 | channel(v[0]) << 16 | channel(v[1]) << 8 | channel(v[2]);
}

/* Each channel is rounded to the nearest, red and blue in one go. Inline, with
 * no loop in it: this runs for every pixel. */
static inline void blend(uint32_t *dst, uint32_t color) {
    uint32_t alpha = color >> 24, rest = 255 - alpha;
    if (!rest) *dst = color;
    if (!rest || !alpha) return;
    uint32_t rb = (color & 0xFF00FF) * alpha + (*dst & 0xFF00FF) * rest + 0x800080;
    uint32_t g = (color >> 8 & 0xFF) * alpha + (*dst >> 8 & 0xFF) * rest + 0x80;
    rb = (rb + (rb >> 8 & 0xFF00FF)) >> 8 & 0xFF00FF;
    *dst = 0xFF000000 | rb | (g + (g >> 8)) >> 8 << 8;
}

/* A script's coordinate as a pixel. */
static int32_t pixel(float v, uint32_t pixels, uint32_t units) {
    v = v * (float)pixels / (float)units;
    if (!isfinite(v)) return 0;
    return v < -1000000.0f ? -1000000 : v > 1000000.0f ? 1000000 : (int32_t)floorf(v + 0.5f);
}

static int32_t pixel_x(float x) { return pixel(x, r2_surface.width, r2_surface.columns); }
static int32_t pixel_y(float y) { return pixel(y, r2_surface.height, r2_surface.rows); }

/* A script's x, y, width and height. */
static box_t box_of(const r2_val *v) {
    return (box_t){pixel_x(v[0].f), pixel_y(v[1].f), pixel_x(v[0].f + v[2].f),
                   pixel_y(v[1].f + v[3].f)};
}

/* Both boxes' part, empty if a first edge is not before a last one. */
static box_t cut(box_t a, box_t b) {
    return (box_t){a.x0 > b.x0 ? a.x0 : b.x0, a.y0 > b.y0 ? a.y0 : b.y0,
                   a.x1 < b.x1 ? a.x1 : b.x1, a.y1 < b.y1 ? a.y1 : b.y1};
}

static bool finite_args(const r2_val *argv, int count) {
    for (int i = 0; i < count; i++) {
        if (!isfinite(argv[i].f)) return false;
    }
    return true;
}

static uint32_t *row_at(int32_t y) {
    return (uint32_t *)r2_surface.pixels + (size_t)y * r2_surface.width;
}

R2_BUILTIN(draw_clip) {
    int argc = (int)(vm->sp - argv);
    if (!r2_open_surface(vm)) return R2_VNIL();
    bool floats = argc == 4;
    for (int i = 0; i < argc; i++) floats &= argv[i].type == R2_FLOAT;
    if (argc && !floats)
        return r2_fail(vm, "draw_clip(): expected () or (float, float, float, float)");
    clip_nothing();
    if (argc && !(argv[2].f < 0.0f || argv[3].f < 0.0f)) clip = cut(box_of(argv), clip);
    return R2_VNIL();
}

R2_BUILTIN(draw_rect) {
    if (!r2_open_surface(vm)) return R2_VNIL();
    uint32_t color = color_of(argv[4].v);
    box_t b = cut(box_of(argv), clip);
    for (int32_t y = b.y0; y < b.y1; y++) {
        uint32_t *at = row_at(y) + b.x0, *end = row_at(y) + b.x1;
        if (color >> 24 == 255) while (at < end) *at++ = color;
        while (at < end) blend(at++, color);
    }
    return R2_VNIL();
}

R2_BUILTIN(draw_line) {
    if (!r2_open_surface(vm)) return R2_VNIL();
    uint32_t color = color_of(argv[4].v);
    if (clip.x0 >= clip.x1 || clip.y0 >= clip.y1 || !finite_args(argv, 4)) return R2_VNIL();

    /* Cut the line to the clip first (Liang-Barsky), so that a long way off
     * the surface takes no time. */
    float sx = (float)r2_surface.width / (float)r2_surface.columns;
    float sy = (float)r2_surface.height / (float)r2_surface.rows;
    float fx = argv[0].f * sx, fy = argv[1].f * sy;
    float dx = argv[2].f * sx - fx, dy = argv[3].f * sy - fy;
    const float way[4] = {-dx, dx, -dy, dy};
    const float room[4] = {fx - (float)clip.x0, (float)(clip.x1 - 1) - fx,
                           fy - (float)clip.y0, (float)(clip.y1 - 1) - fy};
    float from = 0.0f, to = 1.0f;
    for (int i = 0; i < 4; i++) {
        float t = room[i] / way[i];
        if (fabsf(way[i]) < 1e-8f) {
            if (room[i] < 0.0f) return R2_VNIL();
        } else if (way[i] < 0.0f) {
            if (t > from) from = t;
        } else if (t < to) {
            to = t;
        }
        if (from > to) return R2_VNIL();
    }

    int32_t x = (int32_t)floorf(fx + from * dx + 0.5f), y = (int32_t)floorf(fy + from * dy + 0.5f);
    int32_t x1 = (int32_t)floorf(fx + to * dx + 0.5f), y1 = (int32_t)floorf(fy + to * dy + 0.5f);
    int32_t wide = abs(x1 - x), high = -abs(y1 - y), error = wide + high;
    for (;;) {
        if (x >= clip.x0 && x < clip.x1 && y >= clip.y0 && y < clip.y1) blend(row_at(y) + x, color);
        if (x == x1 && y == y1) break;
        int32_t twice = 2 * error;
        if (twice >= high) {
            error += high;
            x += x < x1 ? 1 : -1;
        }
        if (twice <= wide) {
            error += wide;
            y += y < y1 ? 1 : -1;
        }
    }
    return R2_VNIL();
}

static int32_t within(float v, int32_t least, int32_t most) {
    return v < (float)least ? least : v > (float)most ? most : (int32_t)v;
}

/* On which side of the line from a to b a point is, 0 on it. */
static inline float side(const float a[2], const float b[2], float x, float y) {
    return (x - a[0]) * (b[1] - a[1]) - (y - a[1]) * (b[0] - a[0]);
}

R2_BUILTIN(draw_tri) {
    if (argv[6].type != R2_VEC4) return r2_fail(vm, "draw_tri(): expected vec4 color");
    if (!r2_open_surface(vm)) return R2_VNIL();
    uint32_t color = color_of(argv[6].v);
    if (!finite_args(argv, 6)) return R2_VNIL();
    float sx = (float)r2_surface.width / (float)r2_surface.columns;
    float sy = (float)r2_surface.height / (float)r2_surface.rows;
    float a[2] = {argv[0].f * sx, argv[1].f * sy};
    float b[2] = {argv[2].f * sx, argv[3].f * sy};
    float c[2] = {argv[4].f * sx, argv[5].f * sy};
    float area = side(a, b, c[0], c[1]);
    if (fabsf(area) < 1e-4f) return R2_VNIL();
    const float *second = area < 0.0f ? c : b, *third = area < 0.0f ? b : c;

    float x0 = fminf(a[0], fminf(b[0], c[0])), x1 = fmaxf(a[0], fmaxf(b[0], c[0]));
    float y0 = fminf(a[1], fminf(b[1], c[1])), y1 = fmaxf(a[1], fmaxf(b[1], c[1]));
    box_t in = {within(floorf(x0), clip.x0, clip.x1), within(floorf(y0), clip.y0, clip.y1),
                within(ceilf(x1), clip.x0, clip.x1), within(ceilf(y1), clip.y0, clip.y1)};
    for (int32_t y = in.y0; y < in.y1; y++) {
        uint32_t *row = row_at(y);
        for (int32_t x = in.x0; x < in.x1; x++) {
            float px = (float)x + 0.5f, py = (float)y + 0.5f;
            if (side(a, second, px, py) >= 0.0f && side(second, third, px, py) >= 0.0f &&
                side(third, a, px, py) >= 0.0f)
                blend(&row[x], color);
        }
    }
    return R2_VNIL();
}

/* The texel of a picture's side that a pixel shows, or -1 off its edge. */
static inline int32_t texel(int32_t at, int32_t pixels, float from, float size, bool flip,
                            uint32_t texels) {
    float t = ((float)at + 0.5f) / (float)pixels;
    t = from + (flip ? 1.0f - t : t) * size;
    return t < 0.0f || t >= (float)texels ? -1 : (int32_t)t;
}

R2_BUILTIN(draw_image) {
    for (int i = 1; i <= 8; i++) {
        if (argv[i].type != R2_FLOAT)
            return r2_fail(vm, "draw_image(): expected float coordinates");
    }
    if (!r2_open_surface(vm)) return R2_VNIL();
    const r2_image *image = r2_image_get(argv[0].i);
    if (!image) return r2_fail(vm, "draw_image(): invalid image handle");
    const r2_image im = *image; /* no pixel written below can change this one */
    const float *tint = argv[9].v;
    float sw = fabsf(argv[7].f), sh = fabsf(argv[8].f);
    if (!finite_args(argv + 1, 8) || argv[3].f <= 0.0f || argv[4].f <= 0.0f || !(tint[3] > 0.0f))
        return R2_VNIL();
    if (sw == 0.0f) sw = (float)im.w;
    if (sh == 0.0f) sh = (float)im.h;

    box_t all = box_of(argv + 1), b = cut(all, clip);
    for (int32_t y = b.y0; y < b.y1; y++) {
        int32_t v = texel(y - all.y0, all.y1 - all.y0, argv[6].f, sh, argv[8].f < 0.0f, im.h);
        uint32_t *row = row_at(y);
        for (int32_t x = b.x0; v >= 0 && x < b.x1; x++) {
            int32_t u = texel(x - all.x0, all.x1 - all.x0, argv[5].f, sw, argv[7].f < 0.0f, im.w);
            if (u < 0) continue;
            const uint8_t *from = im.rgba + ((size_t)v * im.w + (size_t)u) * 4;
            uint32_t color = channel((float)from[3] / 255.0f * tint[3]);
            if (!color) continue;
            for (int i = 0; i < 3; i++)
                color = color << 8 | channel((float)from[i] / 255.0f * tint[i]);
            blend(&row[x], color);
        }
    }
    return R2_VNIL();
}

/* The pixels between lines of text of this size, and between characters. */
static int text_height(float size, int *width) {
    float high = isfinite(size) ? size * (float)r2_surface.height / (float)r2_surface.rows : 7.0f;
    int height = (int)floorf(fminf(fmaxf(high, 7.0f), 254.0f) + 0.5f);
    *width = gfx_glyph_width(height);
    return height;
}

R2_BUILTIN(draw_text) {
    if (!r2_open_surface(vm)) return R2_VNIL();
    uint32_t color = color_of(argv[4].v), alpha = color >> 24;
    if (!alpha || clip.x0 >= clip.x1 || clip.y0 >= clip.y1) return R2_VNIL();
    int cw, ch = text_height(argv[3].f, &cw);
    struct framebuffer inside = { /* what is not cut off */
        .pixels = row_at(clip.y0) + clip.x0, .stride = r2_surface.stride, .format = PIXEL_ARGB8888,
        .width = (uint32_t)(clip.x1 - clip.x0), .height = (uint32_t)(clip.y1 - clip.y0),
    };
    /* A see-through character is drawn white on black first: how much of
     * each pixel it covers. */
    size_t cover_size = (size_t)cw * (size_t)ch * sizeof(uint32_t);
    uint32_t *cover = alpha < 255 ? (uint32_t *)malloc(cover_size) : NULL;
    struct framebuffer glyph = gfx_surface(cover, (uint32_t)cw, (uint32_t)ch, 0);
    const r2_str *s = (const r2_str *)argv[2].obj;
    int32_t left = pixel_x(argv[0].f), x = left, y = pixel_y(argv[1].f);
    for (uint32_t i = 0; i < s->len; i++, x += cw) {
        char c = s->data[i];
        if (c == '\n') {
            x = left - cw;
            y += ch;
        } else if ((unsigned char)c <= ' ') {
            continue;
        } else if (!cover) {
            gfx_glyph(&inside, x - clip.x0, y - clip.y0, cw, ch, c, color & 0xFFFFFF);
        } else {
            memset(cover, 0, cover_size);
            gfx_glyph(&glyph, 0, 0, cw, ch, c, 0xFFFFFF);
            box_t b = cut((box_t){x, y, x + cw, y + ch}, clip);
            for (int32_t py = b.y0; py < b.y1; py++) {
                for (int32_t px = b.x0; px < b.x1; px++) {
                    uint32_t part = cover[(py - y) * cw + px - x] & 0xFF;
                    if (!part) continue;
                    blend(row_at(py) + px, (color & 0xFFFFFF) | (part * alpha + 127) / 255 << 24);
                }
            }
        }
    }
    free(cover);
    return R2_VNIL();
}

R2_BUILTIN(text_width) {
    if (!r2_open_surface(vm)) return R2_VNIL();
    const char *text = ((r2_str *)argv[0].obj)->data, *end = text + ((r2_str *)argv[0].obj)->len;
    size_t widest = 0;
    while (text <= end) {
        const char *line = (const char *)memchr(text, '\n', (size_t)(end - text));
        if (!line) line = end;
        if ((size_t)(line - text) > widest) widest = (size_t)(line - text);
        text = line + 1;
    }
    int cw;
    (void)text_height(argv[1].f, &cw);
    return R2_VFLT((float)widest * (float)cw * (float)r2_surface.columns / (float)r2_surface.width);
}

/* ---- Images ---- */

r2_image *r2_image_get(int32_t handle) {
    return (r2_image *)r2_slot_get(R2_TABLE(images), handle);
}

R2_BUILTIN(load_image) {
    size_t len;
    uint8_t *own;
    r2_image im = {0};
    const uint8_t *data = r2_read_asset(vm, ((r2_str *)argv[0].obj)->data, &len, &own);
    if (data) im.rgba = r2_decode_image_mem(data, len, &im.w, &im.h);
    free(own);
    r2_image *slot = im.rgba ? (r2_image *)r2_slot_new(R2_TABLE(images)) : NULL;
    if (!slot) {
        free(im.rgba);
        return R2_VNIL();
    }
    im.handle = slot->handle;
    *slot = im;
    return R2_VINT(im.handle);
}

R2_BUILTIN(image_size) {
    const r2_image *im = r2_image_get(argv[0].i);
    if (!im) return r2_fail(vm, "image_size(): invalid image handle");
    return R2_VVEC2((float)im->w, (float)im->h);
}

R2_BUILTIN(free_image) {
    r2_image *im = r2_image_get(argv[0].i);
    if (!im) return R2_VBOOL(0);
    if (im->gl_tex) r2_gfx3d_delete_tex(im->gl_tex);
    free(im->rgba);
    im->handle = 0;
    return R2_VBOOL(1);
}

/* ---- Sound ---- */

int16_t r2_pcm16(float v) {
    return (int16_t)((isnan(v) ? 0.0f : v > 1.0f ? 1.0f : v < -1.0f ? -1.0f : v) * 32767.0f);
}

static unsigned volume_of(float v) {
    return (unsigned)((!(v > 0.0f) ? 0.0f : v > 1.0f ? 1.0f : v) * (float)USER_AUDIO_VOLUME_MAX);
}

static void stop_stream(stream_t *s) {
    (void)sos2_audio_close(s->out);
    s->handle = 0;
}

/* Give the kernel more of what plays, and end what has played. */
static void audio_pump(void) {
    for (stream_t *s = streams; s < streams + STREAMS; s++) {
        const sound_t *sound = (const sound_t *)r2_slot_get(R2_TABLE(sounds), s->sound);
        for (int tries = 0; s->handle && tries < 4; tries++) {
            struct user_audio_status status;
            if (s->at >= sound->frames && s->loop) s->at = 0;
            if (s->at >= sound->frames) {
                if (sos2_audio_status(s->out, &status) != 0 || status.queued == 0) stop_stream(s);
                break;
            }
            uint32_t left = sound->frames - s->at;
            int n = sos2_audio_write(s->out, sound->pcm + (size_t)s->at * 2,
                                     left > 4096 ? 4096 : left);
            if (n <= 0) break;
            s->at += (uint32_t)n;
        }
    }
}

static r2_val add_sound(int16_t *pcm, uint32_t frames) {
    sound_t *s = pcm ? (sound_t *)r2_slot_new(R2_TABLE(sounds)) : NULL;
    if (!s) {
        free(pcm);
        return R2_VNIL();
    }
    s->pcm = pcm;
    s->frames = frames;
    return R2_VINT(s->handle);
}

R2_BUILTIN(load_sound) {
    size_t len;
    uint8_t *own;
    uint32_t frames = 0;
    const uint8_t *data = r2_read_asset(vm, ((r2_str *)argv[0].obj)->data, &len, &own);
    int16_t *pcm = data ? r2_decode_wav_mem(data, len, &frames) : NULL;
    free(own);
    return add_sound(pcm, frames);
}

R2_BUILTIN(sound_from_pcm) {
    const r2_list *l = (const r2_list *)argv[0].obj;
    if (l->len == 0 || l->len > 48000u * 300u) return R2_VNIL();
    int16_t *pcm = (int16_t *)malloc((size_t)l->len * 2 * sizeof(int16_t));
    if (!pcm) return r2_fail(vm, "out of memory");
    for (uint32_t i = 0; i < l->len; i++) {
        if (l->items[i].type != R2_FLOAT) {
            free(pcm);
            return r2_fail(vm, "sound_from_pcm(): samples must be float");
        }
        pcm[i * 2] = pcm[i * 2 + 1] = r2_pcm16(l->items[i].f);
    }
    return add_sound(pcm, l->len);
}

R2_BUILTIN(free_sound) {
    sound_t *sound = (sound_t *)r2_slot_get(R2_TABLE(sounds), argv[0].i);
    if (!sound) return R2_VBOOL(0);
    for (stream_t *s = streams; s < streams + STREAMS; s++) {
        if (s->handle && s->sound == sound->handle) stop_stream(s);
    }
    free(sound->pcm);
    sound->handle = 0;
    return R2_VBOOL(1);
}

R2_BUILTIN(audio_play) {
    if (!r2_slot_get(R2_TABLE(sounds), argv[0].i))
        return r2_fail(vm, "audio_play(): invalid sound handle");
    audio_pump();
    stream_t *s = (stream_t *)r2_slot_new(R2_TABLE(streams));
    if (!s) return R2_VNIL();
    s->out = sos2_audio_open(0);
    if (s->out < 0) {
        s->handle = 0;
        return R2_VNIL();
    }
    (void)sos2_audio_volume(s->out, volume_of(argv[1].f));
    s->sound = argv[0].i;
    s->loop = argv[2].i;
    int32_t handle = s->handle;
    audio_pump();
    return R2_VINT(handle);
}

static stream_t *stream_get(int32_t handle) {
    return (stream_t *)r2_slot_get(R2_TABLE(streams), handle);
}

R2_BUILTIN(audio_stop) {
    stream_t *s = stream_get(argv[0].i);
    if (s) stop_stream(s);
    return R2_VBOOL(s != NULL);
}

R2_BUILTIN(audio_volume) {
    stream_t *s = stream_get(argv[0].i);
    if (s) (void)sos2_audio_volume(s->out, volume_of(argv[1].f));
    return R2_VNIL();
}

R2_BUILTIN(audio_playing) {
    audio_pump();
    return R2_VBOOL(stream_get(argv[0].i) != NULL);
}

/* ---- The program ---- */

#define DECLARE(name, args, expected) R2_BUILTIN(name);
R2_RUNTIME_BUILTINS(DECLARE)
const r2_builtin r2_runtime_builtins[] = {R2_RUNTIME_BUILTINS(R2_ROW)};

/* On the terminal, or over an app's graphics: phones have no other place. */
static void show_error(const r2_vm *vm) {
    struct framebuffer *fb = &r2_surface;
    if (sos2_console_testing || !fb->pixels) {
        if (!sos2_console_testing) start_terminal();
        r2_print_error(vm);
        if (!sos2_console_testing) sos2_console_pause();
        return;
    }
    gfx_rect(fb, 0, 0, (int)fb->columns, (int)fb->rows, 0x1e1418);
    gfx_rect(fb, 16, 16, (int)fb->columns - 32, 36, 0x8f242c);
    gfx_text(fb, 28, 26, "Rabbit2 Runtime Error", 2, 0xffffff);
    gfx_text(fb, 24, 68, vm->error, 2, 0xffd0d0);
    gfx_text(fb, 24, 112, vm->trace, 2, 0xd8dce0);
    gfx_text(fb, 24, (int)fb->rows - 32, "Tap or press a key to exit", 2, 0x9aa4ad);
    (void)sos2_surface_present(fb->pixels, NULL, NULL, 0);

    /* As sos2_console_pause waits, for input that is not still the program's. */
    uint64_t shown = sos2_clock(USER_CLOCK_MONOTONIC);
    for (bool pressed = false; !pressed;) {
        struct user_event ev;
        if (sos2_event_read(&ev, 1, USER_THREAD_WAIT_FOREVER) < 1 ||
            sos2_clock(USER_CLOCK_MONOTONIC) - shown < SOS2_PAUSE_US) continue;
        pressed = (ev.type == USER_EVENT_KEY &&
                   (ev.flags & (USER_EVENT_DOWN | USER_EVENT_REPEAT)) == USER_EVENT_DOWN) ||
                  (ev.type == USER_EVENT_POINTER && ev.code == 1) ||
                  (ev.type == USER_EVENT_TOUCH && ev.flags & USER_EVENT_TOUCH_BEGIN);
    }
}

int rabbit2_run(const void *image) {
    static r2_vm vm;
    if (chdir("/data") != 0) return 1;
    r2_vm_init(&vm);
    vm.print_fn = app_print;
    vm.input_fn = app_input;
    vm.poll_fn = app_poll;
    vm.idle_fn = audio_pump;
    r2_register_builtins(&vm);
    r2_closure *script =
        r2_bundle_load(&vm, (const uint8_t *)image, USER_IMAGE_END - (uintptr_t)image);
    if (script && r2_vm_run(&vm, R2_VOBJ(R2_FN, script))) {
        int32_t i = r2_find_global(&vm, "main", 4);
        if (i >= 0 && vm.globals[i].val.type == R2_FN) r2_vm_run(&vm, vm.globals[i].val);
    }
    if (vm.has_error) show_error(&vm);
    else if (app.term_printed && !r2_surface.pixels) sos2_console_pause();
    return vm.has_error;
}
