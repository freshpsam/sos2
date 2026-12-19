/* Rabbit2 runtime platform: dual-mode surface, 7 raw 2D primitives, input, audio, and entry. */
#ifdef RABBIT2_RUNTIME

#include "rabbit2.h"
#include "r2_internal.h"
#include "r2_keys.h"
#include "../runtime/console.h"
#include <errno.h>
#include <math.h>
#include <sos2.h>
#include <sos2/graphics.h>
#include <sos2/system.h>
#include <sos2/terminal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define R2_MAX_IMAGES  256u
#define R2_MAX_SOUNDS  128u
#define R2_MAX_STREAMS 8u
#define R2_KEY_MAX     256u

typedef struct {
    int16_t *pcm; /* 48 kHz stereo interleaved */
    uint32_t frames;
    uint32_t gen;
    bool used;
} r2_sound_slot;

typedef struct {
    int os_stream;
    int32_t sound_handle;
    uint32_t pos;
    bool loop;
    uint32_t gen;
    bool used;
} r2_stream_slot;

typedef struct {
    bool active;
    bool ended;
    bool began;
    float x, y;
} r2_touch_contact;

typedef struct {
    bool term_started;
    bool term_printed;
    bool gfx_mode;
    bool first_frame_done;
    bool multitouch_on;

    uint32_t surf_w, surf_h;
    uint32_t cols, rows;
    uint32_t visible_rows;
    uint32_t *pixels;
    int32_t clip_x0, clip_y0, clip_x1, clip_y1;

    uint64_t last_frame_us;

    /* Input state for current frame */
    uint8_t key_down[R2_KEY_MAX];
    uint8_t key_pressed[R2_KEY_MAX];
    uint8_t key_released[R2_KEY_MAX];
    char typed[128];
    uint32_t typed_len;

    float ptr_x, ptr_y, ptr_wheel;
    bool ptr_down, ptr_pressed, ptr_released;

    r2_touch_contact touches[USER_TOUCH_CONTACT_MAX];

    struct user_gamepad pads[USER_GAMEPAD_MAX];
    uint32_t pad_prev_pressed[USER_GAMEPAD_MAX];
    int pad_count;

    r2_image_slot images[R2_MAX_IMAGES];
    r2_sound_slot sounds[R2_MAX_SOUNDS];
    r2_stream_slot streams[R2_MAX_STREAMS];
} r2_platform_state;

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static r2_platform_state *plat(r2_vm *vm) {
    return (r2_platform_state *)vm->platform;
}

/* ---- Handle Tables (Images & Sounds) ---- */

int32_t r2_image_alloc(r2_vm *vm, uint32_t w, uint32_t h, uint8_t *rgba) {
    r2_platform_state *p = plat(vm);
    if (!p) return 0;
    for (uint32_t i = 0; i < R2_MAX_IMAGES; i++) {
        if (!p->images[i].used) {
            p->images[i].used = true;
            p->images[i].w = w;
            p->images[i].h = h;
            p->images[i].rgba = rgba;
            p->images[i].gl_tex = 0;
            p->images[i].gen = (p->images[i].gen % 4095u) + 1u;
            return r2_handle_make(R2_HANDLE_IMAGE, p->images[i].gen, i);
        }
    }
    return 0;
}

r2_image_slot *r2_image_get(r2_vm *vm, int32_t handle) {
    r2_platform_state *p = plat(vm);
    if (!p || r2_handle_kind(handle) != R2_HANDLE_IMAGE) return NULL;
    uint32_t slot = r2_handle_slot(handle);
    if (slot >= R2_MAX_IMAGES || !p->images[slot].used ||
        p->images[slot].gen != r2_handle_gen(handle)) return NULL;
    return &p->images[slot];
}

bool r2_image_free(r2_vm *vm, int32_t handle) {
    r2_image_slot *im = r2_image_get(vm, handle);
    if (!im) return false;
    if (im->gl_tex) {
        r2_gfx3d_delete_tex(vm, im->gl_tex);
        im->gl_tex = 0;
    }
    free(im->rgba);
    im->rgba = NULL;
    im->used = false;
    return true;
}

int32_t r2_sound_alloc(r2_vm *vm, int16_t *pcm, uint32_t frame_count) {
    r2_platform_state *p = plat(vm);
    if (!p) return 0;
    for (uint32_t i = 0; i < R2_MAX_SOUNDS; i++) {
        if (!p->sounds[i].used) {
            p->sounds[i].used = true;
            p->sounds[i].pcm = pcm;
            p->sounds[i].frames = frame_count;
            p->sounds[i].gen = (p->sounds[i].gen % 4095u) + 1u;
            return r2_handle_make(R2_HANDLE_SOUND, p->sounds[i].gen, i);
        }
    }
    return 0;
}

static r2_sound_slot *sound_get(r2_vm *vm, int32_t handle) {
    r2_platform_state *p = plat(vm);
    if (!p || r2_handle_kind(handle) != R2_HANDLE_SOUND) return NULL;
    uint32_t slot = r2_handle_slot(handle);
    if (slot >= R2_MAX_SOUNDS || !p->sounds[slot].used ||
        p->sounds[slot].gen != r2_handle_gen(handle)) return NULL;
    return &p->sounds[slot];
}

bool r2_sound_free(r2_vm *vm, int32_t handle) {
    r2_platform_state *p = plat(vm);
    r2_sound_slot *snd = sound_get(vm, handle);
    if (!snd) return false;
    for (uint32_t i = 0; i < R2_MAX_STREAMS; i++) {
        if (p->streams[i].used && p->streams[i].sound_handle == handle) {
            (void)sos2_audio_close(p->streams[i].os_stream);
            p->streams[i].used = false;
        }
    }
    free(snd->pcm);
    snd->pcm = NULL;
    snd->used = false;
    return true;
}

/* ---- Console Callbacks (Lazy Terminal Start) ---- */

static void ensure_terminal(r2_platform_state *p) {
    if (!p->term_started && !p->gfx_mode) {
        term_start();
        p->term_started = true;
    }
}

static void rt_print_cb(void *ctx, const char *data, size_t len) {
    r2_platform_state *p = (r2_platform_state *)ctx;
    if (sos2_console_testing && (!sos2_console_interactive || p->gfx_mode)) {
        sos2_terminal_write(data, len);
        return;
    }
    if (p->gfx_mode) return; /* silent in graphics mode */
    ensure_terminal(p);
    p->term_printed = true;
    for (size_t i = 0; i < len; i++) {
        term_putchar(data[i] ? data[i] : ' ');
    }
}

static int rt_input_cb(void *ctx, char *buf, size_t cap) {
    if (sos2_console_testing && !sos2_console_interactive) {
        size_t n = 0;
        int c;
        while ((c = term_getchar()) != TERM_KEY_CTRL_D && c != '\n')
            if (c != '\r' && n + 1 < cap) buf[n++] = (char)c;
        buf[n] = 0;
        return (int)n;
    }
    r2_platform_state *p = (r2_platform_state *)ctx;
    if (p->gfx_mode) {
        buf[0] = '\0';
        return 0;
    }
    ensure_terminal(p);
    p->term_printed = false;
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

static int rt_poll_cb(void *ctx) {
    r2_platform_state *p = (r2_platform_state *)ctx;
    if (p->term_started && !p->gfx_mode) {
        term_poll();
        return term_stop != 0;
    }
    return 0;
}

/* ---- Surface Init & Event Pump ---- */

void r2_platform_init(r2_vm *vm) {
    r2_platform_state *p = (r2_platform_state *)calloc(1, sizeof(r2_platform_state));
    vm->platform = p;
    vm->print_fn = rt_print_cb;
    vm->input_fn = rt_input_cb;
    vm->poll_fn = rt_poll_cb;
    vm->io_ctx = p;
}

void r2_platform_shutdown(r2_vm *vm) {
    r2_platform_state *p = plat(vm);
    if (!p) return;
    r2_gfx3d_shutdown(vm);
    for (uint32_t i = 0; i < R2_MAX_STREAMS; i++) {
        if (p->streams[i].used) {
            (void)sos2_audio_close(p->streams[i].os_stream);
            p->streams[i].used = false;
        }
    }
    for (uint32_t i = 0; i < R2_MAX_SOUNDS; i++) {
        free(p->sounds[i].pcm);
    }
    for (uint32_t i = 0; i < R2_MAX_IMAGES; i++) {
        free(p->images[i].rgba);
    }
    free(p->pixels);
    free(p);
    vm->platform = NULL;
}

bool r2_platform_is_graphics(const r2_vm *vm) {
    const r2_platform_state *p = (const r2_platform_state *)vm->platform;
    return p && p->gfx_mode;
}

void r2_platform_ensure_graphics(r2_vm *vm) {
    r2_platform_state *p = plat(vm);
    if (!p || p->gfx_mode) return;
    p->surf_w = sos2_surface_width();
    p->surf_h = sos2_surface_height();
    if (!p->surf_w || !p->surf_h) {
        r2_error(vm, "no display surface available");
        return;
    }
    p->pixels = (uint32_t *)calloc((size_t)p->surf_w * p->surf_h, sizeof(uint32_t));
    if (!p->pixels) {
        r2_error(vm, "out of memory allocating surface");
        return;
    }
    p->cols = gfx_layout_columns(p->surf_w, p->surf_h, USER_SURFACE_HEIGHT);
    p->rows = USER_SURFACE_HEIGHT;
    p->visible_rows = p->rows;
    p->clip_x0 = 0;
    p->clip_y0 = 0;
    p->clip_x1 = (int32_t)p->surf_w;
    p->clip_y1 = (int32_t)p->surf_h;
    p->gfx_mode = true;
    p->last_frame_us = now_us();
    (void)sos2_surface_keyboard(0);
}

uint32_t *r2_platform_pixels(r2_vm *vm, uint32_t *w, uint32_t *h, uint32_t *cols, uint32_t *rows) {
    r2_platform_state *p = plat(vm);
    if (!p || !p->gfx_mode) return NULL;
    if (w) *w = p->surf_w;
    if (h) *h = p->surf_h;
    if (cols) *cols = p->cols;
    if (rows) *rows = p->rows;
    return p->pixels;
}

static char map_us_key(uint32_t code, uint32_t mods) {
    if (mods & (USER_KEY_CTRL | USER_KEY_ALT | USER_KEY_META)) return 0;
    bool shift = (mods & USER_KEY_SHIFT) != 0;
    bool caps = (mods & USER_KEY_CAPS_LOCK) != 0;
    char c = 0;
    if (code >= 16 && code <= 25) c = "qwertyuiop"[code - 16];
    else if (code >= 30 && code <= 38) c = "asdfghjkl"[code - 30];
    else if (code >= 44 && code <= 50) c = "zxcvbnm"[code - 44];
    if (c) return (shift != caps) ? (char)(c - 'a' + 'A') : c;
    if (code >= 2 && code <= 11) return (shift ? "!@#$%^&*()" : "1234567890")[code - 2];
    static const struct { uint32_t code; char plain, shifted; } extra[] = {
        {12, '-', '_'}, {13, '=', '+'}, {26, '[', '{'}, {27, ']', '}'},
        {39, ';', ':'}, {40, '\'', '"'}, {41, '`', '~'}, {43, '\\', '|'},
        {51, ',', '<'}, {52, '.', '>'}, {53, '/', '?'}, {57, ' ', ' '},
    };
    for (size_t i = 0; i < sizeof(extra) / sizeof(extra[0]); i++) {
        if (extra[i].code == code) return shift ? extra[i].shifted : extra[i].plain;
    }
    return 0;
}

static void process_event(r2_platform_state *p, const struct user_event *ev) {
    switch (ev->type) {
        case USER_EVENT_SURFACE:
            p->visible_rows = (uint32_t)ev->y;
            break;
        case USER_EVENT_RESET:
            memset(p->key_down, 0, sizeof(p->key_down));
            p->ptr_down = false;
            memset(p->touches, 0, sizeof(p->touches));
            break;
        case USER_EVENT_KEY: {
            uint32_t code = ev->code;
            bool down = (ev->flags & USER_EVENT_DOWN) != 0;
            bool repeat = (ev->flags & USER_EVENT_REPEAT) != 0;
            if (code < R2_KEY_MAX) {
                if (down && !repeat) {
                    if (!p->key_down[code]) p->key_pressed[code] = 1;
                    p->key_down[code] = 1;
                } else if (!down) {
                    if (p->key_down[code]) p->key_released[code] = 1;
                    p->key_down[code] = 0;
                }
            }
            if (down) {
                char ch = map_us_key(code, ev->modifiers);
                if (ch && p->typed_len < sizeof(p->typed) - 1) {
                    p->typed[p->typed_len++] = ch;
                }
            }
            break;
        }
        case USER_EVENT_POINTER:
            p->ptr_x = (float)ev->x;
            p->ptr_y = (float)ev->y;
            if (ev->flags & USER_EVENT_CANCEL) {
                if (p->ptr_down) p->ptr_released = true;
                p->ptr_down = false;
            } else if (ev->code == 1) {
                p->ptr_down = true;
                p->ptr_pressed = true;
            } else if (ev->code == 2) {
                p->ptr_down = false;
                p->ptr_released = true;
            } else {
                p->ptr_down = (ev->flags & USER_EVENT_DOWN) != 0;
            }
            break;
        case USER_EVENT_WHEEL:
            p->ptr_wheel += (float)ev->delta_y;
            break;
        case USER_EVENT_TOUCH: {
            uint32_t id = ev->code;
            if (id >= USER_TOUCH_CONTACT_MAX) break;
            r2_touch_contact *tc = &p->touches[id];
            tc->x = (float)ev->x;
            tc->y = (float)ev->y;
            if (ev->flags & USER_EVENT_CANCEL) {
                tc->active = true;
                tc->ended = true;
            } else if (ev->flags & USER_EVENT_TOUCH_BEGIN) {
                tc->active = true;
                tc->began = true;
                tc->ended = false;
            } else if (ev->flags & USER_EVENT_DOWN) {
                tc->active = true;
                tc->ended = false;
            } else {
                tc->active = true;
                tc->ended = true;
            }
            break;
        }
        default:
            break;
    }
}

void r2_platform_audio_pump(r2_vm *vm) {
    r2_platform_state *p = plat(vm);
    if (!p) return;
    for (uint32_t i = 0; i < R2_MAX_STREAMS; i++) {
        r2_stream_slot *st = &p->streams[i];
        if (!st->used) continue;
        r2_sound_slot *snd = sound_get(vm, st->sound_handle);
        if (!snd || snd->frames == 0) {
            (void)sos2_audio_close(st->os_stream);
            st->used = false;
            continue;
        }
        /* Feed chunks while the kernel queue accepts frames. */
        for (int tries = 0; tries < 4; tries++) {
            if (st->pos >= snd->frames) {
                if (st->loop) {
                    st->pos = 0;
                } else {
                    struct user_audio_status status;
                    if (sos2_audio_status(st->os_stream, &status) != 0 || status.queued == 0) {
                        (void)sos2_audio_close(st->os_stream);
                        st->used = false;
                    }
                    break;
                }
            }
            uint32_t rem = snd->frames - st->pos;
            if (rem > 4096u) rem = 4096u;
            int wrote = sos2_audio_write(st->os_stream, snd->pcm + (size_t)st->pos * 2, rem);
            if (wrote <= 0) break;
            st->pos += (uint32_t)wrote;
        }
    }
}

r2_val r2_b_frame(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc; (void)argv;
    r2_platform_ensure_graphics(vm);
    if (vm->has_error) return R2_VNIL();
    r2_platform_state *p = plat(vm);

    if (p->first_frame_done && p->visible_rows > 0) {
        (void)sos2_surface_present(p->pixels, NULL, NULL, 0);
    }
    p->first_frame_done = true;

    r2_platform_audio_pump(vm);

    /* Clear per-frame edges and finished touch contacts. */
    memset(p->key_pressed, 0, sizeof(p->key_pressed));
    memset(p->key_released, 0, sizeof(p->key_released));
    p->typed_len = 0;
    p->ptr_pressed = false;
    p->ptr_released = false;
    p->ptr_wheel = 0.0f;
    for (unsigned i = 0; i < USER_TOUCH_CONTACT_MAX; i++) {
        if (p->touches[i].ended) {
            p->touches[i].active = false;
            p->touches[i].ended = false;
        }
        p->touches[i].began = false;
    }

    /* Pace to ~60 Hz while draining input events immediately. */
    uint64_t now = now_us();
    uint64_t target = p->last_frame_us + 16667ull;
    struct user_event evs[32];
    for (;;) {
        uint32_t wait_us = 0;
        if (p->visible_rows == 0) {
            wait_us = USER_THREAD_WAIT_FOREVER;
        } else if (now < target) {
            uint64_t rem = target - now;
            wait_us = rem > 16667ull ? 16667u : (uint32_t)rem;
        }
        int n = sos2_event_read(evs, 32, wait_us);
        for (int i = 0; i < n; i++) process_event(p, &evs[i]);
        now = now_us();
        if (p->visible_rows == 0) {
            p->last_frame_us = now;
            continue;
        }
        if (n == 0 || now >= target) break;
    }
    /* Drain any remaining queued events without blocking. */
    for (;;) {
        int n = sos2_event_read(evs, 32, 0);
        if (n <= 0) break;
        for (int i = 0; i < n; i++) process_event(p, &evs[i]);
    }

    /* Poll USB gamepads. */
    for (unsigned i = 0; i < USER_GAMEPAD_MAX; i++) {
        p->pad_prev_pressed[i] = p->pads[i].pressed;
    }
    int pc = sos2_gamepad_read(p->pads, USER_GAMEPAD_MAX);
    p->pad_count = pc > 0 ? pc : 0;

    r2_platform_audio_pump(vm);

    float dt = (float)(now - p->last_frame_us) * 1e-6f;
    p->last_frame_us = now;
    if (dt < 0.0f) dt = 0.0f;
    if (dt > 0.1f) dt = 0.1f;

    /* Reset clip rect at start of each frame. */
    p->clip_x0 = 0;
    p->clip_y0 = 0;
    p->clip_x1 = (int32_t)p->surf_w;
    p->clip_y1 = (int32_t)p->surf_h;
    return R2_VFLT(dt);
}

/* ---- Input Builtins ---- */

r2_val r2_b_screen_size(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc; (void)argv;
    r2_platform_ensure_graphics(vm);
    if (vm->has_error) return R2_VNIL();
    r2_platform_state *p = plat(vm);
    return R2_VVEC2((float)p->cols, (float)p->visible_rows);
}

static int resolve_key_code(r2_vm *vm, r2_val v, int *alt_code) {
    if (alt_code) *alt_code = -1;
    if (v.type == R2_INT) return (v.i >= 0 && v.i < (int32_t)R2_KEY_MAX) ? v.i : -1;
    if (v.type != R2_STR) {
        r2_error(vm, "key code must be int or str");
        return -1;
    }
    return r2_key_code(((r2_str *)v.obj)->data, alt_code);
}

r2_val r2_b_key_down(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    r2_platform_state *p = plat(vm);
    int alt = -1;
    int c = resolve_key_code(vm, argv[0], &alt);
    if (c < 0 || !p) return R2_VBOOL(0);
    return R2_VBOOL(p->key_down[c] != 0 || (alt >= 0 && p->key_down[alt] != 0));
}

r2_val r2_b_key_pressed(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    r2_platform_state *p = plat(vm);
    int alt = -1;
    int c = resolve_key_code(vm, argv[0], &alt);
    if (c < 0 || !p) return R2_VBOOL(0);
    return R2_VBOOL(p->key_pressed[c] != 0 || (alt >= 0 && p->key_pressed[alt] != 0));
}

r2_val r2_b_key_released(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    r2_platform_state *p = plat(vm);
    int alt = -1;
    int c = resolve_key_code(vm, argv[0], &alt);
    if (c < 0 || !p) return R2_VBOOL(0);
    return R2_VBOOL(p->key_released[c] != 0 || (alt >= 0 && p->key_released[alt] != 0));
}

r2_val r2_b_input_text(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc; (void)argv;
    r2_platform_state *p = plat(vm);
    r2_str *s = r2_str_new(vm, p ? p->typed : "", p ? p->typed_len : 0);
    return s ? R2_VOBJ(R2_STR, s) : R2_VNIL();
}

r2_val r2_b_keyboard_show(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_BOOL) { r2_error(vm, "keyboard_show(): expected bool"); return R2_VNIL(); }
    (void)sos2_surface_keyboard(argv[0].i ? 1 : 0);
    return R2_VNIL();
}

r2_val r2_b_clipboard_get(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc; (void)argv;
    int len = sos2_clipboard_read(NULL, 0);
    if (len <= 0) {
        r2_str *e = r2_str_new(vm, "", 0);
        return e ? R2_VOBJ(R2_STR, e) : R2_VNIL();
    }
    if (len > 65536) len = 65536;
    char *buf = (char *)malloc((size_t)len);
    if (!buf) return R2_VNIL();
    int n = sos2_clipboard_read(buf, (size_t)len);
    if (n < 0) n = 0;
    if (n > len) n = len;
    r2_str *s = r2_str_new(vm, buf, (uint32_t)n);
    free(buf);
    return s ? R2_VOBJ(R2_STR, s) : R2_VNIL();
}

r2_val r2_b_clipboard_set(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_STR) { r2_error(vm, "clipboard_set(): expected str"); return R2_VNIL(); }
    r2_str *s = (r2_str *)argv[0].obj;
    return R2_VBOOL(sos2_clipboard_write(s->data, s->len) == 0);
}

r2_val r2_b_haptic(r2_vm *vm, int argc, r2_val *argv) {
    (void)vm; (void)argc; (void)argv;
    (void)sos2_haptic_tap();
    return R2_VNIL();
}

r2_val r2_b_pointer(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc; (void)argv;
    r2_platform_state *p = plat(vm);
    r2_map *m = r2_map_new(vm);
    if (!m) return R2_VNIL();
    r2_gc_push(vm, R2_VOBJ(R2_MAP, m));
    r2_map_set_cstr(vm, m, "x", R2_VFLT(p ? p->ptr_x : 0.0f));
    r2_map_set_cstr(vm, m, "y", R2_VFLT(p ? p->ptr_y : 0.0f));
    r2_map_set_cstr(vm, m, "down", R2_VBOOL(p && p->ptr_down));
    r2_map_set_cstr(vm, m, "pressed", R2_VBOOL(p && p->ptr_pressed));
    r2_map_set_cstr(vm, m, "released", R2_VBOOL(p && p->ptr_released));
    r2_map_set_cstr(vm, m, "wheel", R2_VFLT(p ? p->ptr_wheel : 0.0f));
    r2_gc_pop(vm, 1);
    return R2_VOBJ(R2_MAP, m);
}

r2_val r2_b_touches(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc; (void)argv;
    r2_platform_state *p = plat(vm);
    if (p && !p->multitouch_on) {
        (void)sos2_surface_multitouch(1);
        p->multitouch_on = true;
    }
    r2_list *l = r2_list_new(vm, 4);
    if (!l) return R2_VNIL();
    r2_gc_push(vm, R2_VOBJ(R2_LIST, l));
    if (p) {
        for (unsigned i = 0; i < USER_TOUCH_CONTACT_MAX; i++) {
            const r2_touch_contact *tc = &p->touches[i];
            if (!tc->active) continue;
            r2_map *m = r2_map_new(vm);
            if (!m) break;
            r2_gc_push(vm, R2_VOBJ(R2_MAP, m));
            r2_map_set_cstr(vm, m, "id", R2_VINT((int32_t)i));
            r2_map_set_cstr(vm, m, "x", R2_VFLT(tc->x));
            r2_map_set_cstr(vm, m, "y", R2_VFLT(tc->y));
            const char *ph = tc->ended ? "end" : tc->began ? "begin" : "move";
            r2_str *phs = r2_str_from_cstr(vm, ph);
            r2_map_set_cstr(vm, m, "phase", phs ? R2_VOBJ(R2_STR, phs) : R2_VNIL());
            r2_list_push(vm, l, R2_VOBJ(R2_MAP, m));
            r2_gc_pop(vm, 1);
        }
    }
    r2_gc_pop(vm, 1);
    return R2_VOBJ(R2_LIST, l);
}

r2_val r2_b_pad_connected(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_INT) { r2_error(vm, "pad_connected(): expected int"); return R2_VNIL(); }
    r2_platform_state *p = plat(vm);
    int s = argv[0].i;
    if (!p || s < 0 || s >= p->pad_count) return R2_VBOOL(0);
    return R2_VBOOL((p->pads[s].flags & USER_GAMEPAD_CONNECTED) != 0);
}

r2_val r2_b_pad_axis(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_INT || argv[1].type != R2_INT) {
        r2_error(vm, "pad_axis(): expected (int, int)");
        return R2_VNIL();
    }
    r2_platform_state *p = plat(vm);
    int s = argv[0].i, ax = argv[1].i;
    if (!p || s < 0 || s >= p->pad_count || !(p->pads[s].flags & USER_GAMEPAD_CONNECTED) ||
        ax < 0 || ax >= (int)p->pads[s].axis_count) return R2_VFLT(0.0f);
    return R2_VFLT((float)p->pads[s].axes[ax] / (float)USER_GAMEPAD_VALUE_MAX);
}

r2_val r2_b_pad_down(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_INT || argv[1].type != R2_INT) {
        r2_error(vm, "pad_down(): expected (int, int)");
        return R2_VNIL();
    }
    r2_platform_state *p = plat(vm);
    int s = argv[0].i, b = argv[1].i;
    if (!p || s < 0 || s >= p->pad_count || !(p->pads[s].flags & USER_GAMEPAD_CONNECTED) ||
        b < 0 || b >= 32) return R2_VBOOL(0);
    return R2_VBOOL((p->pads[s].pressed & (1u << b)) != 0);
}

r2_val r2_b_pad_pressed(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_INT || argv[1].type != R2_INT) {
        r2_error(vm, "pad_pressed(): expected (int, int)");
        return R2_VNIL();
    }
    r2_platform_state *p = plat(vm);
    int s = argv[0].i, b = argv[1].i;
    if (!p || s < 0 || s >= p->pad_count || !(p->pads[s].flags & USER_GAMEPAD_CONNECTED) ||
        b < 0 || b >= 32) return R2_VBOOL(0);
    uint32_t mask = 1u << b;
    return R2_VBOOL(((p->pads[s].pressed & mask) != 0) && ((p->pad_prev_pressed[s] & mask) == 0));
}

/* ---- The 7 Raw 2D Primitives ---- */

static inline uint8_t f2u8(float x) {
    if (!(x > 0.0f)) return 0;
    if (x >= 1.0f) return 255;
    return (uint8_t)(x * 255.0f + 0.5f);
}

static inline void blend_pixel(uint32_t *dst, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (a == 0) return;
    if (a == 255) {
        *dst = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
        return;
    }
    uint32_t d = *dst;
    uint32_t dr = (d >> 16) & 0xFFu, dg = (d >> 8) & 0xFFu, db = d & 0xFFu;
    uint32_t ia = 255u - a;
    uint32_t rr = (r * a + dr * ia + 127u) / 255u;
    uint32_t rg = (g * a + dg * ia + 127u) / 255u;
    uint32_t rb = (b * a + db * ia + 127u) / 255u;
    *dst = 0xFF000000u | (rr << 16) | (rg << 8) | rb;
}

static inline int32_t clamp_px_f(float v) {
    if (!isfinite(v)) return 0;
    if (v < -1000000.0f) return -1000000;
    if (v > 1000000.0f) return 1000000;
    return (int32_t)floorf(v + 0.5f);
}

static inline int32_t lx_to_px(const r2_platform_state *p, float x) {
    return clamp_px_f(x * (float)p->surf_w / (float)p->cols);
}

static inline int32_t ly_to_py(const r2_platform_state *p, float y) {
    return clamp_px_f(y * (float)p->surf_h / (float)p->rows);
}

r2_val r2_b_draw_clip(r2_vm *vm, int argc, r2_val *argv) {
    r2_platform_ensure_graphics(vm);
    if (vm->has_error) return R2_VNIL();
    r2_platform_state *p = plat(vm);
    if (argc == 0) {
        p->clip_x0 = 0; p->clip_y0 = 0;
        p->clip_x1 = (int32_t)p->surf_w; p->clip_y1 = (int32_t)p->surf_h;
        return R2_VNIL();
    }
    if (argc != 4 || argv[0].type != R2_FLOAT || argv[1].type != R2_FLOAT ||
        argv[2].type != R2_FLOAT || argv[3].type != R2_FLOAT) {
        r2_error(vm, "draw_clip(): expected () or (float, float, float, float)");
        return R2_VNIL();
    }
    if (argv[2].f < 0.0f || argv[3].f < 0.0f) {
        p->clip_x0 = 0; p->clip_y0 = 0;
        p->clip_x1 = (int32_t)p->surf_w; p->clip_y1 = (int32_t)p->surf_h;
        return R2_VNIL();
    }
    int32_t x0 = lx_to_px(p, argv[0].f);
    int32_t y0 = ly_to_py(p, argv[1].f);
    int32_t x1 = lx_to_px(p, argv[0].f + argv[2].f);
    int32_t y1 = ly_to_py(p, argv[1].f + argv[3].f);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int32_t)p->surf_w) x1 = (int32_t)p->surf_w;
    if (y1 > (int32_t)p->surf_h) y1 = (int32_t)p->surf_h;
    if (x1 < x0) x1 = x0;
    if (y1 < y0) y1 = y0;
    p->clip_x0 = x0; p->clip_y0 = y0;
    p->clip_x1 = x1; p->clip_y1 = y1;
    return R2_VNIL();
}

r2_val r2_b_draw_rect(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_FLOAT || argv[1].type != R2_FLOAT ||
        argv[2].type != R2_FLOAT || argv[3].type != R2_FLOAT || argv[4].type != R2_VEC4) {
        r2_error(vm, "draw_rect(): expected (float, float, float, float, vec4)");
        return R2_VNIL();
    }
    r2_platform_ensure_graphics(vm);
    if (vm->has_error) return R2_VNIL();
    r2_platform_state *p = plat(vm);
    uint8_t r = f2u8(argv[4].v[0]), g = f2u8(argv[4].v[1]),
            b = f2u8(argv[4].v[2]), a = f2u8(argv[4].v[3]);
    if (a == 0) return R2_VNIL();

    int32_t x0 = lx_to_px(p, argv[0].f);
    int32_t y0 = ly_to_py(p, argv[1].f);
    int32_t x1 = lx_to_px(p, argv[0].f + argv[2].f);
    int32_t y1 = ly_to_py(p, argv[1].f + argv[3].f);
    if (x0 < p->clip_x0) x0 = p->clip_x0;
    if (y0 < p->clip_y0) y0 = p->clip_y0;
    if (x1 > p->clip_x1) x1 = p->clip_x1;
    if (y1 > p->clip_y1) y1 = p->clip_y1;
    if (x0 >= x1 || y0 >= y1) return R2_VNIL();

    uint32_t solid = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
    for (int32_t y = y0; y < y1; y++) {
        uint32_t *row = p->pixels + (size_t)y * p->surf_w + x0;
        int32_t n = x1 - x0;
        if (a == 255) {
            for (int32_t i = 0; i < n; i++) row[i] = solid;
        } else {
            for (int32_t i = 0; i < n; i++) blend_pixel(&row[i], r, g, b, a);
        }
    }
    return R2_VNIL();
}

r2_val r2_b_draw_line(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_FLOAT || argv[1].type != R2_FLOAT ||
        argv[2].type != R2_FLOAT || argv[3].type != R2_FLOAT || argv[4].type != R2_VEC4) {
        r2_error(vm, "draw_line(): expected (float, float, float, float, vec4)");
        return R2_VNIL();
    }
    r2_platform_ensure_graphics(vm);
    if (vm->has_error) return R2_VNIL();
    r2_platform_state *p = plat(vm);
    uint8_t r = f2u8(argv[4].v[0]), g = f2u8(argv[4].v[1]),
            b = f2u8(argv[4].v[2]), a = f2u8(argv[4].v[3]);
    if (a == 0 || p->clip_x0 >= p->clip_x1 || p->clip_y0 >= p->clip_y1) return R2_VNIL();
    if (!isfinite(argv[0].f) || !isfinite(argv[1].f) ||
        !isfinite(argv[2].f) || !isfinite(argv[3].f)) return R2_VNIL();

    /* Liang-Barsky clip in pixel space so huge/off-screen lines never overflow or stall. */
    float scale_x = (float)p->surf_w / (float)p->cols;
    float scale_y = (float)p->surf_h / (float)p->rows;
    float fx0 = argv[0].f * scale_x, fy0 = argv[1].f * scale_y;
    float fx1 = argv[2].f * scale_x, fy1 = argv[3].f * scale_y;
    float fdx = fx1 - fx0, fdy = fy1 - fy0;
    float xmin = (float)p->clip_x0, xmax = (float)(p->clip_x1 - 1);
    float ymin = (float)p->clip_y0, ymax = (float)(p->clip_y1 - 1);
    float t0 = 0.0f, t1 = 1.0f;
    float lp[4] = {-fdx, fdx, -fdy, fdy};
    float lq[4] = {fx0 - xmin, xmax - fx0, fy0 - ymin, ymax - fy0};
    for (int i = 0; i < 4; i++) {
        if (fabsf(lp[i]) < 1e-8f) {
            if (lq[i] < 0.0f) return R2_VNIL();
        } else {
            float t = lq[i] / lp[i];
            if (lp[i] < 0.0f) {
                if (t > t1) return R2_VNIL();
                if (t > t0) t0 = t;
            } else {
                if (t < t0) return R2_VNIL();
                if (t < t1) t1 = t;
            }
        }
    }

    int32_t x0 = (int32_t)floorf(fx0 + t0 * fdx + 0.5f);
    int32_t y0 = (int32_t)floorf(fy0 + t0 * fdy + 0.5f);
    int32_t x1 = (int32_t)floorf(fx0 + t1 * fdx + 0.5f);
    int32_t y1 = (int32_t)floorf(fy0 + t1 * fdy + 0.5f);
    int32_t dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int32_t dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int32_t err = dx + dy;
    int32_t max_steps = dx - dy + 2;
    for (int32_t step = 0; step < max_steps; step++) {
        if (x0 >= p->clip_x0 && x0 < p->clip_x1 && y0 >= p->clip_y0 && y0 < p->clip_y1) {
            blend_pixel(&p->pixels[(size_t)y0 * p->surf_w + x0], r, g, b, a);
        }
        if (x0 == x1 && y0 == y1) break;
        int32_t e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
    return R2_VNIL();
}

static inline float tri_edge(float ax, float ay, float bx, float by, float px, float py) {
    return (px - ax) * (by - ay) - (py - ay) * (bx - ax);
}

r2_val r2_b_draw_tri(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    for (int i = 0; i < 6; i++) {
        if (argv[i].type != R2_FLOAT) {
            r2_error(vm, "draw_tri(): expected 6 floats and vec4 color");
            return R2_VNIL();
        }
    }
    if (argv[6].type != R2_VEC4) {
        r2_error(vm, "draw_tri(): expected vec4 color");
        return R2_VNIL();
    }
    r2_platform_ensure_graphics(vm);
    if (vm->has_error) return R2_VNIL();
    r2_platform_state *p = plat(vm);
    uint8_t r = f2u8(argv[6].v[0]), g = f2u8(argv[6].v[1]),
            b = f2u8(argv[6].v[2]), a = f2u8(argv[6].v[3]);
    if (a == 0) return R2_VNIL();

    float sx = (float)p->surf_w / (float)p->cols;
    float sy = (float)p->surf_h / (float)p->rows;
    for (int i = 0; i < 6; i++) {
        if (!isfinite(argv[i].f)) return R2_VNIL();
    }
    float x0 = argv[0].f * sx, y0 = argv[1].f * sy;
    float x1 = argv[2].f * sx, y1 = argv[3].f * sy;
    float x2 = argv[4].f * sx, y2 = argv[5].f * sy;

    float area = tri_edge(x0, y0, x1, y1, x2, y2);
    if (fabsf(area) < 1e-4f) return R2_VNIL();
    if (area < 0.0f) {
        float tx = x1, ty = y1;
        x1 = x2; y1 = y2;
        x2 = tx; y2 = ty;
    }

    float fminx = x0 < x1 ? (x0 < x2 ? x0 : x2) : (x1 < x2 ? x1 : x2);
    float fmaxx = x0 > x1 ? (x0 > x2 ? x0 : x2) : (x1 > x2 ? x1 : x2);
    float fminy = y0 < y1 ? (y0 < y2 ? y0 : y2) : (y1 < y2 ? y1 : y2);
    float fmaxy = y0 > y1 ? (y0 > y2 ? y0 : y2) : (y1 > y2 ? y1 : y2);

    if (fmaxx < (float)p->clip_x0 || fminx > (float)p->clip_x1 ||
        fmaxy < (float)p->clip_y0 || fminy > (float)p->clip_y1) return R2_VNIL();
    int32_t minx = fminx < (float)p->clip_x0 ? p->clip_x0 : (int32_t)floorf(fminx);
    int32_t miny = fminy < (float)p->clip_y0 ? p->clip_y0 : (int32_t)floorf(fminy);
    int32_t maxx = fmaxx > (float)p->clip_x1 ? p->clip_x1 : (int32_t)ceilf(fmaxx);
    int32_t maxy = fmaxy > (float)p->clip_y1 ? p->clip_y1 : (int32_t)ceilf(fmaxy);

    for (int32_t y = miny; y < maxy; y++) {
        float py = (float)y + 0.5f;
        uint32_t *row = p->pixels + (size_t)y * p->surf_w;
        for (int32_t x = minx; x < maxx; x++) {
            float px = (float)x + 0.5f;
            if (tri_edge(x0, y0, x1, y1, px, py) >= 0.0f &&
                tri_edge(x1, y1, x2, y2, px, py) >= 0.0f &&
                tri_edge(x2, y2, x0, y0, px, py) >= 0.0f) {
                blend_pixel(&row[x], r, g, b, a);
            }
        }
    }
    return R2_VNIL();
}

r2_val r2_b_draw_image(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_INT || argv[9].type != R2_VEC4) {
        r2_error(vm, "draw_image(): expected (int, 8 floats, vec4)");
        return R2_VNIL();
    }
    for (int i = 1; i <= 8; i++) {
        if (argv[i].type != R2_FLOAT) {
            r2_error(vm, "draw_image(): expected float coordinates");
            return R2_VNIL();
        }
    }
    r2_platform_ensure_graphics(vm);
    if (vm->has_error) return R2_VNIL();
    r2_platform_state *p = plat(vm);
    r2_image_slot *im = r2_image_get(vm, argv[0].i);
    if (!im || !im->rgba) { r2_error(vm, "draw_image(): invalid image handle"); return R2_VNIL(); }

    float dx = argv[1].f, dy = argv[2].f, dw = argv[3].f, dh = argv[4].f;
    float sx = argv[5].f, sy = argv[6].f, sw = argv[7].f, sh = argv[8].f;
    if (!isfinite(dx) || !isfinite(dy) || !isfinite(dw) || !isfinite(dh) ||
        !isfinite(sx) || !isfinite(sy) || !isfinite(sw) || !isfinite(sh)) return R2_VNIL();
    bool flip_x = sw < 0.0f, flip_y = sh < 0.0f;
    if (flip_x) sw = -sw;
    if (flip_y) sh = -sh;
    if (sw == 0.0f) sw = (float)im->w;
    if (sh == 0.0f) sh = (float)im->h;
    if (dw <= 0.0f || dh <= 0.0f) return R2_VNIL();

    float tr = argv[9].v[0], tg = argv[9].v[1], tb = argv[9].v[2], ta = argv[9].v[3];
    if (!(ta > 0.0f)) return R2_VNIL();

    int32_t px0 = lx_to_px(p, dx), py0 = ly_to_py(p, dy);
    int32_t px1 = lx_to_px(p, dx + dw), py1 = ly_to_py(p, dy + dh);
    int32_t total_w = px1 - px0, total_h = py1 - py0;
    if (total_w <= 0 || total_h <= 0) return R2_VNIL();

    int32_t cx0 = px0 < p->clip_x0 ? p->clip_x0 : px0;
    int32_t cy0 = py0 < p->clip_y0 ? p->clip_y0 : py0;
    int32_t cx1 = px1 > p->clip_x1 ? p->clip_x1 : px1;
    int32_t cy1 = py1 > p->clip_y1 ? p->clip_y1 : py1;
    if (cx0 >= cx1 || cy0 >= cy1) return R2_VNIL();

    for (int32_t y = cy0; y < cy1; y++) {
        float v = ((float)(y - py0) + 0.5f) / (float)total_h;
        if (flip_y) v = 1.0f - v;
        float fsy = sy + v * sh;
        if (fsy < 0.0f || fsy >= (float)im->h) continue;
        uint32_t isy = (uint32_t)floorf(fsy);
        if (isy >= im->h) continue;
        const uint8_t *srow = im->rgba + (size_t)isy * im->w * 4;
        uint32_t *drow = p->pixels + (size_t)y * p->surf_w;
        for (int32_t x = cx0; x < cx1; x++) {
            float u = ((float)(x - px0) + 0.5f) / (float)total_w;
            if (flip_x) u = 1.0f - u;
            float fsx = sx + u * sw;
            if (fsx < 0.0f || fsx >= (float)im->w) continue;
            uint32_t isx = (uint32_t)floorf(fsx);
            if (isx >= im->w) continue;
            const uint8_t *sp = srow + (size_t)isx * 4;
            uint8_t sa = f2u8(((float)sp[3] / 255.0f) * ta);
            if (sa == 0) continue;
            uint8_t sr = f2u8(((float)sp[0] / 255.0f) * tr);
            uint8_t sg = f2u8(((float)sp[1] / 255.0f) * tg);
            uint8_t sb = f2u8(((float)sp[2] / 255.0f) * tb);
            blend_pixel(&drow[x], sr, sg, sb, sa);
        }
    }
    return R2_VNIL();
}

static int text_cell_px(const r2_platform_state *p, float size, int *out_w) {
    float fch = isfinite(size) ? size * (float)p->surf_h / (float)p->rows : 7.0f;
    if (fch < 7.0f) fch = 7.0f;
    if (fch > 254.0f) fch = 254.0f;
    int ch = (int)floorf(fch + 0.5f);
    if (out_w) *out_w = gfx_glyph_width(ch);
    return ch;
}

r2_val r2_b_draw_text(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_FLOAT || argv[1].type != R2_FLOAT ||
        argv[2].type != R2_STR || argv[3].type != R2_FLOAT || argv[4].type != R2_VEC4) {
        r2_error(vm, "draw_text(): expected (float, float, str, float, vec4)");
        return R2_VNIL();
    }
    r2_platform_ensure_graphics(vm);
    if (vm->has_error) return R2_VNIL();
    r2_platform_state *p = plat(vm);
    uint8_t r = f2u8(argv[4].v[0]), g = f2u8(argv[4].v[1]),
            b = f2u8(argv[4].v[2]), a = f2u8(argv[4].v[3]);
    if (a == 0 || p->clip_x0 >= p->clip_x1 || p->clip_y0 >= p->clip_y1) return R2_VNIL();

    int cw = 0;
    int ch = text_cell_px(p, argv[3].f, &cw);
    if (cw <= 0) return R2_VNIL();

    struct framebuffer sub = {
        .pixels = p->pixels + (size_t)p->clip_y0 * p->surf_w + p->clip_x0,
        .width = (uint32_t)(p->clip_x1 - p->clip_x0),
        .height = (uint32_t)(p->clip_y1 - p->clip_y0),
        .stride = p->surf_w * 4u,
        .format = PIXEL_ARGB8888,
        .turned = false,
        .columns = 0,
        .rows = 0,
    };

    uint32_t rgb = ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
    int32_t start_x = lx_to_px(p, argv[0].f) - p->clip_x0;
    int32_t pen_x = start_x;
    int32_t pen_y = ly_to_py(p, argv[1].f) - p->clip_y0;
    const r2_str *s = (const r2_str *)argv[2].obj;

    uint32_t *scratch = NULL;
    if (a < 255) {
        scratch = (uint32_t *)malloc((size_t)cw * (size_t)ch * sizeof(uint32_t));
    }

    for (uint32_t i = 0; i < s->len; i++) {
        char c = s->data[i];
        if (c == '\n') {
            pen_x = start_x;
            pen_y += ch;
            continue;
        }
        if ((unsigned char)c > ' ') {
            if (a == 255 || !scratch) {
                gfx_glyph(&sub, pen_x, pen_y, cw, ch, c, rgb);
            } else {
                memset(scratch, 0, (size_t)cw * (size_t)ch * sizeof(uint32_t));
                struct framebuffer gfb = {
                    .pixels = scratch, .width = (uint32_t)cw, .height = (uint32_t)ch,
                    .stride = (uint32_t)cw * 4u, .format = PIXEL_ARGB8888,
                };
                gfx_glyph(&gfb, 0, 0, cw, ch, c, 0xFFFFFFu);
                for (int gy = 0; gy < ch; gy++) {
                    int dy = pen_y + gy;
                    if (dy < 0 || dy >= (int)sub.height) continue;
                    uint32_t *drow = (uint32_t *)((uint8_t *)sub.pixels + (size_t)dy * sub.stride);
                    for (int gx = 0; gx < cw; gx++) {
                        int dx = pen_x + gx;
                        if (dx < 0 || dx >= (int)sub.width) continue;
                        uint32_t cov = scratch[(size_t)gy * (size_t)cw + (size_t)gx] & 0xFFu;
                        if (!cov) continue;
                        uint8_t alpha = (uint8_t)((cov * a + 127u) / 255u);
                        blend_pixel(&drow[dx], r, g, b, alpha);
                    }
                }
            }
        }
        pen_x += cw;
    }
    free(scratch);
    return R2_VNIL();
}

r2_val r2_b_text_width(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_STR || argv[1].type != R2_FLOAT) {
        r2_error(vm, "text_width(): expected (str, float)");
        return R2_VNIL();
    }
    r2_platform_ensure_graphics(vm);
    if (vm->has_error) return R2_VNIL();
    r2_platform_state *p = plat(vm);
    int cw = 0;
    (void)text_cell_px(p, argv[1].f, &cw);
    const r2_str *s = (const r2_str *)argv[0].obj;
    uint32_t max_chars = 0, cur = 0;
    for (uint32_t i = 0; i < s->len; i++) {
        if (s->data[i] == '\n') {
            if (cur > max_chars) max_chars = cur;
            cur = 0;
        } else {
            cur++;
        }
    }
    if (cur > max_chars) max_chars = cur;
    float px_w = (float)max_chars * (float)cw;
    return R2_VFLT(px_w * (float)p->cols / (float)p->surf_w);
}

/* ---- Image & Audio Builtins ---- */

r2_val r2_b_load_image(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_STR) { r2_error(vm, "load_image(): expected str"); return R2_VNIL(); }
    size_t len = 0;
    uint8_t *raw = r2_read_asset_or_file(vm, ((r2_str *)argv[0].obj)->data, &len);
    if (!raw) return R2_VNIL();
    uint32_t w = 0, h = 0;
    uint8_t *rgba = r2_decode_image_mem(raw, len, &w, &h);
    free(raw);
    if (!rgba) return R2_VNIL();
    int32_t handle = r2_image_alloc(vm, w, h, rgba);
    if (!handle) { free(rgba); return R2_VNIL(); }
    return R2_VINT(handle);
}

r2_val r2_b_image_size(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_INT) { r2_error(vm, "image_size(): expected int"); return R2_VNIL(); }
    r2_image_slot *im = r2_image_get(vm, argv[0].i);
    if (!im) { r2_error(vm, "image_size(): invalid image handle"); return R2_VNIL(); }
    return R2_VVEC2((float)im->w, (float)im->h);
}

r2_val r2_b_free_image(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_INT) { r2_error(vm, "free_image(): expected int"); return R2_VNIL(); }
    return R2_VBOOL(r2_image_free(vm, argv[0].i));
}

r2_val r2_b_load_sound(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_STR) { r2_error(vm, "load_sound(): expected str"); return R2_VNIL(); }
    size_t len = 0;
    uint8_t *raw = r2_read_asset_or_file(vm, ((r2_str *)argv[0].obj)->data, &len);
    if (!raw) return R2_VNIL();
    uint32_t frames = 0;
    int16_t *pcm = r2_decode_wav_mem(raw, len, &frames);
    free(raw);
    if (!pcm) return R2_VNIL();
    int32_t handle = r2_sound_alloc(vm, pcm, frames);
    if (!handle) { free(pcm); return R2_VNIL(); }
    return R2_VINT(handle);
}

r2_val r2_b_sound_from_pcm(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_LIST) { r2_error(vm, "sound_from_pcm(): expected list of float"); return R2_VNIL(); }
    r2_list *l = (r2_list *)argv[0].obj;
    if (l->len == 0 || l->len > 48000u * 300u) return R2_VNIL();
    int16_t *pcm = (int16_t *)malloc((size_t)l->len * 2 * sizeof(int16_t));
    if (!pcm) { r2_error(vm, "out of memory"); return R2_VNIL(); }
    for (uint32_t i = 0; i < l->len; i++) {
        if (l->items[i].type != R2_FLOAT) {
            free(pcm);
            r2_error(vm, "sound_from_pcm(): samples must be float");
            return R2_VNIL();
        }
        float v = l->items[i].f;
        if (isnan(v)) v = 0.0f;
        if (v > 1.0f) v = 1.0f;
        if (v < -1.0f) v = -1.0f;
        int16_t s = (int16_t)(v * 32767.0f);
        pcm[i * 2] = s;
        pcm[i * 2 + 1] = s;
    }
    int32_t handle = r2_sound_alloc(vm, pcm, l->len);
    if (!handle) { free(pcm); return R2_VNIL(); }
    return R2_VINT(handle);
}

r2_val r2_b_free_sound(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_INT) { r2_error(vm, "free_sound(): expected int"); return R2_VNIL(); }
    return R2_VBOOL(r2_sound_free(vm, argv[0].i));
}

r2_val r2_b_audio_play(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_INT || argv[1].type != R2_FLOAT || argv[2].type != R2_BOOL) {
        r2_error(vm, "audio_play(): expected (int, float, bool)");
        return R2_VNIL();
    }
    r2_platform_state *p = plat(vm);
    r2_sound_slot *snd = sound_get(vm, argv[0].i);
    if (!p || !snd) { r2_error(vm, "audio_play(): invalid sound handle"); return R2_VNIL(); }

    r2_platform_audio_pump(vm);
    int slot = -1;
    for (uint32_t i = 0; i < R2_MAX_STREAMS; i++) {
        if (!p->streams[i].used) { slot = (int)i; break; }
    }
    if (slot < 0) return R2_VNIL();

    int os_stream = sos2_audio_open(0);
    if (os_stream < 0) return R2_VNIL();
    float vol = argv[1].f;
    if (!(vol > 0.0f)) vol = 0.0f;
    if (vol > 1.0f) vol = 1.0f;
    (void)sos2_audio_volume(os_stream, (unsigned)(vol * (float)USER_AUDIO_VOLUME_MAX));

    r2_stream_slot *st = &p->streams[slot];
    st->used = true;
    st->os_stream = os_stream;
    st->sound_handle = argv[0].i;
    st->pos = 0;
    st->loop = argv[2].i != 0;
    st->gen = (st->gen % 4095u) + 1u;

    r2_platform_audio_pump(vm);
    return R2_VINT(r2_handle_make(R2_HANDLE_STREAM, st->gen, (uint32_t)slot));
}

static r2_stream_slot *stream_get(r2_vm *vm, int32_t handle) {
    r2_platform_state *p = plat(vm);
    if (!p || r2_handle_kind(handle) != R2_HANDLE_STREAM) return NULL;
    uint32_t slot = r2_handle_slot(handle);
    if (slot >= R2_MAX_STREAMS || !p->streams[slot].used ||
        p->streams[slot].gen != r2_handle_gen(handle)) return NULL;
    return &p->streams[slot];
}

r2_val r2_b_audio_stop(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_INT) { r2_error(vm, "audio_stop(): expected int"); return R2_VNIL(); }
    r2_stream_slot *st = stream_get(vm, argv[0].i);
    if (!st) return R2_VBOOL(0);
    (void)sos2_audio_close(st->os_stream);
    st->used = false;
    return R2_VBOOL(1);
}

r2_val r2_b_audio_volume(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_INT || argv[1].type != R2_FLOAT) {
        r2_error(vm, "audio_volume(): expected (int, float)");
        return R2_VNIL();
    }
    r2_stream_slot *st = stream_get(vm, argv[0].i);
    if (!st) return R2_VNIL();
    float vol = argv[1].f;
    if (!(vol > 0.0f)) vol = 0.0f;
    if (vol > 1.0f) vol = 1.0f;
    (void)sos2_audio_volume(st->os_stream, (unsigned)(vol * (float)USER_AUDIO_VOLUME_MAX));
    return R2_VNIL();
}

r2_val r2_b_audio_playing(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_INT) { r2_error(vm, "audio_playing(): expected int"); return R2_VNIL(); }
    r2_platform_audio_pump(vm);
    return R2_VBOOL(stream_get(vm, argv[0].i) != NULL);
}

/* ---- Crash Screen & Standalone App Entry ---- */

void r2_platform_show_error(r2_vm *vm) {
    r2_platform_state *p = plat(vm);
    if (!p) return;
    if (sos2_console_testing || !p->gfx_mode) {
        if (!sos2_console_testing) ensure_terminal(p);
        term_print("error: ");
        term_print(vm->error);
        term_putchar('\n');
        if (vm->trace[0]) term_print(vm->trace);
        if (!sos2_console_testing) term_getchar();
        return;
    }
    /* Draw crisp on-screen crash overlay so errors are readable on phones without Telnet. */
    struct framebuffer fb = {
        .pixels = p->pixels, .width = p->surf_w, .height = p->surf_h,
        .stride = p->surf_w * 4u, .format = PIXEL_ARGB8888,
        .columns = p->cols, .rows = p->rows,
    };
    gfx_rect(&fb, 0, 0, (int)p->cols, (int)p->rows, 0x1e1418);
    gfx_rect(&fb, 16, 16, (int)p->cols - 32, 36, 0x8f242c);
    gfx_text(&fb, 28, 26, "Rabbit2 Runtime Error", 2, 0xffffff);
    gfx_text(&fb, 24, 68, vm->error, 2, 0xffd0d0);
    if (vm->trace[0]) gfx_text(&fb, 24, 112, vm->trace, 2, 0xd8dce0);
    gfx_text(&fb, 24, (int)p->rows - 32, "Tap or press a key to exit", 2, 0x9aa4ad);
    (void)sos2_surface_present(p->pixels, NULL, NULL, 0);

    struct user_event evs[8];
    for (;;) {
        int n = sos2_event_read(evs, 8, USER_THREAD_WAIT_FOREVER);
        for (int i = 0; i < n; i++) {
            if ((evs[i].type == USER_EVENT_KEY && (evs[i].flags & USER_EVENT_DOWN)) ||
                (evs[i].type == USER_EVENT_POINTER && evs[i].code == 1) ||
                (evs[i].type == USER_EVENT_TOUCH && (evs[i].flags & USER_EVENT_TOUCH_BEGIN))) {
                return;
            }
        }
    }
}

int rabbit2_run(const void *image) {
    if (chdir("/data") != 0) return 1;

    r2_vm vm;
    r2_vm_init(&vm);
    r2_platform_init(&vm);
    r2_register_builtins(&vm, true);

    r2_closure *init_cl = NULL;
    int32_t main_g = -1;
    uintptr_t img_addr = (uintptr_t)image;
    size_t max_payload = (img_addr >= USER_IMAGE_BASE && img_addr < USER_IMAGE_END)
                             ? (size_t)(USER_IMAGE_END - img_addr) : 0;
    if (!r2_bundle_load(&vm, image, max_payload, &init_cl, &main_g)) {
        r2_platform_show_error(&vm);
        r2_platform_shutdown(&vm);
        r2_vm_free(&vm);
        return 1;
    }

    r2_val out = R2_VNIL();
    bool ok = r2_vm_run_closure(&vm, init_cl, &out);
    if (ok && !vm.has_error && main_g >= 0 && (uint32_t)main_g < vm.global_count &&
        vm.globals[main_g].type == R2_FN) {
        ok = r2_vm_call(&vm, vm.globals[main_g], 0, NULL, &out);
    }

    int rc = 0;
    if (!ok || vm.has_error) {
        r2_platform_show_error(&vm);
        rc = 1;
    } else {
        r2_platform_state *p = plat(&vm);
        if (p && !p->gfx_mode && p->term_printed) {
            term_getchar();
        }
    }

    r2_platform_shutdown(&vm);
    r2_vm_free(&vm);
    return rc;
}

#endif /* RABBIT2_RUNTIME */
