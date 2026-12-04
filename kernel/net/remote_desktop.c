#include "remote_desktop.h"
#include "des.h"
#include "display.h"
#include "fdt.h"
#include "fs.h"
#include "network.h"
#include "page_host.h"
#include "pixel_frame.h"
#include "platform.h"
#include "vm.h"
#include "lwip/netif.h"
#include "lwip/tcp.h"

/* The VNC server (remote_desktop.h). CPU 0 runs the protocol in the network
 * poll. Its I/O worker reads and saves the device password.
 *
 * The viewer is sent 16-pixel tiles. The display's damage only says where to
 * look: the server keeps a copy of what the viewer has (the shadow, held
 * while one is connected) and sends the tiles that differ from it, so a
 * frame's bounding box costs what really changed in it. An update goes in
 * two passes, since its message starts with the count of its rectangles:
 * the damaged tiles compared, then the differing ones sent as the desktop
 * holds them by then, each copied to the shadow as it goes. A page's scroll
 * moves the shadow first and goes ahead of the update's tiles as a CopyRect,
 * which leaves the exposed strip to send. Tiles go as Hextile where the
 * viewer takes it, which makes flat tiles a few bytes, else raw, in the
 * viewer's pixel format.
 *
 * Each poll compares or sends at most STEP_TILES tiles (the pixels the
 * display scales a turn) and writes what TCP's send buffer takes. */
enum {
    TILE = 16,
    COLUMNS_MAX = (WEB_WIDTH_MAX + TILE - 1) / TILE,
    ROWS = (SCREEN_HEIGHT + TILE - 1) / TILE,
    TILES_MAX = COLUMNS_MAX * ROWS,
    STEP_TILES = 64,
    STEP_MESSAGES = 32,
    /* A viewer and one more connection, which becomes the viewer once it
     * knows the password. */
    CLIENTS = 2,
    /* A connection's received bytes: its login's, then, as the kernel's
     * sockets hold theirs (network.c), all that TCP's window lets a viewer
     * send before the poll reads it, so that none is refused: lwIP offers
     * refused bytes again only four times a second. */
    LOGIN_BYTES = 4096,
    VIEWER_BYTES = TCP_WND,
    VIEWER_PAGES = (VIEWER_BYTES + PAGE_SIZE - 1) / PAGE_SIZE,
    SEND_BYTES = 16384,
    /* A tile's most: its rectangle's header, Hextile's byte, its pixels. */
    TILE_BYTES_MAX = 12 + 1 + TILE * TILE * 4,
    SCROLLS = 4,
    HANDSHAKE_US = 10000000,
    PASSWORD_RETRY_US = 30000000,
    /* After a wrong password nothing may connect for this long: 27^8
     * passwords, a guess every two seconds. */
    REFUSAL_US = 2000000,
    KEEPALIVE_IDLE_MS = 30000,
    KEEPALIVE_INTERVAL_MS = 5000,
    KEEPALIVE_COUNT = 3
};

_Static_assert(TILE_BYTES_MAX <= SEND_BYTES, "a tile must fit the send buffer");

enum { ENCODING_RAW = 0, ENCODING_COPYRECT = 1, ENCODING_HEXTILE = 5 };

enum {
    HEXTILE_RAW = 1,
    HEXTILE_BACKGROUND = 2,
    HEXTILE_FOREGROUND = 4,
    HEXTILE_SUBRECTS = 8,
    HEXTILE_COLOURED = 16
};

/* A tile's damage: to compare with the shadow, or to send whatever the
 * shadow holds (the viewer asked for the region whole). */
enum { CLEAN, DIRTY, FORCED };

enum phase { FREE, VERSION, SECURITY, CHALLENGE, RESPONSE, CLIENT_INIT, MESSAGE, ENCODINGS };

struct client {
    struct tcp_pcb *pcb;
    enum phase phase;
    unsigned minor; /* RFB 3.3, 3.7 or 3.8 */
    bool failed;    /* closed, lost or wrong: the poll drops it */
    uint64_t deadline;
    uint8_t challenge[16];
    /* The received bytes' ring: login, or the viewer's (state.received). */
    uint8_t *ring;
    unsigned size, head, count;
    unsigned skip;      /* bytes of a message to pass over */
    unsigned encodings; /* of SetEncodings, still to come */
    uint8_t login[LOGIN_BYTES];
};

/* The viewer's pixels: each channel's value at its place, by the desktop's
 * 8-bit one. */
struct format {
    unsigned bytes; /* a pixel's: 1, 2 or 4 */
    bool big, native;
    uint32_t red[256], green[256], blue[256];
};

struct copy {
    struct user_pixel_rect from, to;
};

static const char password_characters[] = "ACDEFHJKLMNPRTUVWXY23456789";

static struct {
    const struct framebuffer *desktop;
    unsigned width, columns, tiles;
    bool on; /* requested, even while waiting for a password */
    enum { LOAD_PASSWORD, GENERATE_PASSWORD, SAVE_PASSWORD, PASSWORD_READY } password_state;
    char password[REMOTE_PASSWORD_MAX + 1];
    uint64_t password_retry;
    struct tcp_pcb *listener;
    uint64_t now, refused_until;
    struct client clients[CLIENTS];
    /* The viewer's address, and what the desktop last told of it. */
    ip4_addr_t peer, shown_peer;

    struct client *viewer;
    uint32_t *shadow;
    uint8_t *received;
    /* In use, and as the viewer last asked, taken when the next update
     * starts: one in the making keeps its format. */
    struct format format, wanted_format;
    bool format_wanted;
    bool hextile, copyrect, wanted_hextile, wanted_copyrect, reading_hextile, reading_copyrect;
    bool requested, requested_again, damaged;

    enum { IDLE, SCAN, SEND } stage;

    unsigned at, run_end;
    /* Scrolls to come, and those the shadow has had whose CopyRects wait for
     * the update's first bytes; SCROLLS in all. */
    struct user_pixel_scroll scrolls[SCROLLS];
    struct copy copies[SCROLLS];
    unsigned scroll_count, copy_count;
    uint8_t dirty[TILES_MAX], sending[TILES_MAX];
    /* The viewer's keys and button, as last sent on. */
    bool held[256];
    uint8_t buttons;
    unsigned send_length, send_sent;
    uint8_t send[SEND_BYTES];
} state __attribute__((section(".cpu_private")));

static const uint8_t native_format[16] = {32, 24, 0, 1, 0, 255, 0, 255, 0, 255, 16, 8, 0};

static unsigned get16(const uint8_t *p) { return (unsigned)p[0] << 8 | p[1]; }

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint8_t *put16(uint8_t *out, unsigned value) {
    *out++ = (uint8_t)(value >> 8);
    *out++ = (uint8_t)value;
    return out;
}

static uint8_t *put32(uint8_t *out, uint32_t value) {
    return put16(put16(out, value >> 16), value & 0xffff);
}

static uint8_t *put_rect(uint8_t *out, unsigned x, unsigned y, unsigned width, unsigned height,
                         uint32_t encoding) {
    return put32(put16(put16(put16(put16(out, x), y), width), height), encoding);
}

static const uint32_t *desktop_row(unsigned x, unsigned y) {
    return (const uint32_t *)state.desktop->pixels + (size_t)y * state.width + x;
}

static uint32_t *shadow_row(unsigned x, unsigned y) {
    return state.shadow + (size_t)y * state.width + x;
}

static unsigned shadow_pages(void) {
    return (unsigned)(((size_t)state.width * SCREEN_HEIGHT * 4 + PAGE_SIZE - 1) / PAGE_SIZE);
}

unsigned remote_desktop_held_pages(void) {
    return state.viewer ? shadow_pages() + VIEWER_PAGES : 0;
}

/* SetPixelFormat's 16 bytes: true colour of 8, 16 or 32 bits, any shifts and
 * maxima. False for what the server does not send (a colour map). */
static bool format_set(struct format *f, const uint8_t *p) {
    unsigned bits = p[0], maxima[3] = {get16(p + 4), get16(p + 6), get16(p + 8)};
    if ((bits != 8 && bits != 16 && bits != 32) || !p[3]) return false;
    for (unsigned i = 0; i < 3; ++i)
        if (p[10 + i] >= bits || (uint64_t)maxima[i] << p[10 + i] >> bits) return false;
    f->bytes = bits / 8;
    f->big = p[2] != 0;
    f->native = !memcmp(p, native_format, 13);
    for (unsigned i = 0; i < 256; ++i) {
        f->red[i] = (i * maxima[0] + 127) / 255 << p[10];
        f->green[i] = (i * maxima[1] + 127) / 255 << p[11];
        f->blue[i] = (i * maxima[2] + 127) / 255 << p[12];
    }
    return true;
}

static uint8_t *put_pixel(uint8_t *out, uint32_t rgb) {
    const struct format *f = &state.format;
    uint32_t v = f->red[rgb >> 16 & 255] | f->green[rgb >> 8 & 255] | f->blue[rgb & 255];
    if (f->bytes == 1) *out++ = (uint8_t)v;
    else if (f->bytes == 2) {
        out[f->big ? 1 : 0] = (uint8_t)v;
        out[f->big ? 0 : 1] = (uint8_t)(v >> 8);
        out += 2;
    } else if (f->big) out = put32(out, v);
    else {
        for (unsigned i = 0; i < 4; ++i) out[i] = (uint8_t)(v >> (8 * i));
        out += 4;
    }
    return out;
}

/* Damage. */

static void mark(unsigned x, unsigned y, unsigned width, unsigned height, uint8_t level) {
    if (x >= state.width || y >= SCREEN_HEIGHT || !width || !height) return;
    if (width > state.width - x) width = state.width - x;
    if (height > SCREEN_HEIGHT - y) height = SCREEN_HEIGHT - y;
    for (unsigned row = y / TILE; row <= (y + height - 1) / TILE; ++row)
        for (unsigned column = x / TILE; column <= (x + width - 1) / TILE; ++column) {
            uint8_t *tile = &state.dirty[row * state.columns + column];
            if (*tile < level) *tile = level;
        }
    state.damaged = true;
}

void remote_desktop_damage(const struct framebuffer *source, unsigned x, unsigned y, unsigned width,
                           unsigned height) {
    if (state.viewer && source == state.desktop) mark(x, y, width, height, DIRTY);
}

/* The compared tiles go back to be compared again. */
static void scan_again(void) {
    for (unsigned i = 0; i < state.tiles; ++i) {
        if (state.dirty[i] < state.sending[i]) state.dirty[i] = state.sending[i];
        state.sending[i] = CLEAN;
    }
    state.stage = IDLE;
    state.damaged = true;
}

void remote_desktop_scroll(const struct user_pixel_scroll *scroll, unsigned top) {
    if (!state.viewer || !scroll->rect.width || !scroll->rect.height ||
        scroll->rect.x >= state.width || scroll->rect.width > state.width - scroll->rect.x ||
        top >= SCREEN_HEIGHT || scroll->rect.y >= SCREEN_HEIGHT - top ||
        scroll->rect.height > SCREEN_HEIGHT - top - scroll->rect.y)
        return;
    struct user_pixel_scroll s = *scroll;
    s.rect.y += top;
    /* The desktop holds the scrolled pixels now, the display's damage for
     * them comes over the next turns: an update started between the two
     * would send the move without the strip it exposed. */
    mark(s.rect.x, s.rect.y, s.rect.width, s.rect.height, DIRTY);
    if (!state.wanted_copyrect || state.scroll_count + state.copy_count == SCROLLS) return;
    state.scrolls[state.scroll_count++] = s;
    /* Tiles found changed before the move may be the moved ones. */
    if (state.stage == SCAN) scan_again();
}

/* Sending. */

static void reply(struct client *c, const void *bytes, unsigned length) {
    if (c->failed || !c->pcb) return;
    if (tcp_write(c->pcb, bytes, (u16_t)length, TCP_WRITE_FLAG_COPY) != ERR_OK) c->failed = true;
    else (void)tcp_output(c->pcb);
}

static void flush(void) {
    struct client *c = state.viewer;
    while (state.send_sent < state.send_length) {
        unsigned length = state.send_length - state.send_sent, room = tcp_sndbuf(c->pcb);
        if (length > room) length = room;
        if (!length) break;
        err_t error =
            tcp_write(c->pcb, state.send + state.send_sent, (u16_t)length, TCP_WRITE_FLAG_COPY);
        if (error == ERR_MEM) break; /* lwIP's queue is full: after the next acknowledgement */
        if (error != ERR_OK) {
            c->failed = true;
            return;
        }
        state.send_sent += length;
    }
    (void)tcp_output(c->pcb);
    if (state.send_sent == state.send_length) state.send_sent = state.send_length = 0;
}

struct tile {
    unsigned x, y, width, height;
};

static struct tile tile_at(unsigned index) {
    unsigned x = index % state.columns * TILE, y = index / state.columns * TILE;
    return (struct tile){x, y, state.width - x < TILE ? state.width - x : TILE,
                         SCREEN_HEIGHT - y < TILE ? SCREEN_HEIGHT - y : TILE};
}

static bool tile_differs(unsigned index) {
    struct tile t = tile_at(index);
    for (unsigned row = 0; row < t.height; ++row)
        if (memcmp(desktop_row(t.x, t.y + row), shadow_row(t.x, t.y + row), t.width * 4))
            return true;
    return false;
}

/* A tile as Hextile: one colour; or a background (the tile's majority
 * colour, when it has one) under rectangles of a second colour or of any
 * colours, found greedily, wide then tall; or its pixels, once those
 * rectangles would take more. */
static uint8_t *hextile(uint8_t *out, struct tile t) {
    uint32_t pixels[TILE * TILE], background = 0, first = *desktop_row(t.x, t.y) & 0xffffff,
                                  second = 0;
    unsigned count = 0, votes = 0;
    bool two = false, many = false;
    for (unsigned y = 0; y < t.height; ++y) {
        const uint32_t *row = desktop_row(t.x, t.y + y);
        for (unsigned x = 0; x < t.width; ++x) {
            uint32_t pixel = row[x] & 0xffffff;
            pixels[count++] = pixel;
            if (!votes) {
                background = pixel;
                votes = 1;
            } else if (pixel == background) ++votes;
            else --votes;
            if (pixel == first) continue;
            if (!two) {
                two = true;
                second = pixel;
            } else if (pixel != second) many = true;
        }
    }
    if (!two) {
        *out++ = HEXTILE_BACKGROUND;
        return put_pixel(out, first);
    }
    unsigned raw = count * state.format.bytes, each = 2 + (many ? state.format.bytes : 0),
             rectangles = 0;
    uint8_t *start = out, *counted;
    uint16_t covered[TILE] = {0};
    *out++ = HEXTILE_BACKGROUND | HEXTILE_SUBRECTS | (many ? HEXTILE_COLOURED : HEXTILE_FOREGROUND);
    out = put_pixel(out, background);
    if (!many) out = put_pixel(out, background == first ? second : first);
    counted = out++;
    for (unsigned y = 0; y < t.height; ++y)
        for (unsigned x = 0; x < t.width; ++x) {
            uint32_t pixel = pixels[y * t.width + x];
            if (pixel == background || (covered[y] >> x & 1)) continue;
            unsigned width = 1, height = 1;
            while (x + width < t.width && pixels[y * t.width + x + width] == pixel &&
                   !(covered[y] >> (x + width) & 1))
                ++width;
            uint16_t span = (uint16_t)(((1u << width) - 1) << x);
            for (; y + height < t.height; ++height) {
                unsigned same = 0;
                while (same < width && pixels[(y + height) * t.width + x + same] == pixel) ++same;
                if (same < width || (covered[y + height] & span)) break;
            }
            for (unsigned row = 0; row < height; ++row) covered[y + row] |= span;
            if (++rectangles > 255 || (unsigned)(out - start) + each > raw) goto raw_tile;
            if (many) out = put_pixel(out, pixel);
            *out++ = (uint8_t)(x << 4 | y);
            *out++ = (uint8_t)((width - 1) << 4 | (height - 1));
        }
    *counted = (uint8_t)rectangles;
    return out;
raw_tile:
    out = start;
    *out++ = HEXTILE_RAW;
    for (unsigned i = 0; i < count; ++i) out = put_pixel(out, pixels[i]);
    return out;
}

/* The tile as the desktop holds it now, to the viewer and to the shadow. A
 * Hextile rectangle is a row's run of tiles to send, a raw one a tile. */
static void send_tile(unsigned index) {
    struct tile t = tile_at(index);
    uint8_t *out = state.send + state.send_length;
    if (state.hextile) {
        if (index >= state.run_end) {
            unsigned last = index, row_end = (index / state.columns + 1) * state.columns;
            while (last + 1 < row_end && state.sending[last + 1]) ++last;
            state.run_end = last + 1;
            struct tile end = tile_at(last);
            out = put_rect(out, t.x, t.y, end.x + end.width - t.x, t.height, ENCODING_HEXTILE);
        }
        out = hextile(out, t);
    } else {
        out = put_rect(out, t.x, t.y, t.width, t.height, ENCODING_RAW);
        for (unsigned row = 0; row < t.height; ++row) {
            const uint32_t *pixels = desktop_row(t.x, t.y + row);
            if (state.format.native) {
                memcpy(out, pixels, t.width * 4);
                out += t.width * 4;
            } else
                for (unsigned x = 0; x < t.width; ++x) out = put_pixel(out, pixels[x]);
        }
    }
    for (unsigned row = 0; row < t.height; ++row)
        memcpy(shadow_row(t.x, t.y + row), desktop_row(t.x, t.y + row), t.width * 4);
    state.send_length = (unsigned)(out - state.send);
}

/* An update starts: the viewer's latest format and encodings, then the
 * queued scrolls, moved in the shadow as the viewer will move them. None
 * while a tile is forced: the viewer may hold nothing to move there. */
static void update_begin(void) {
    if (state.format_wanted) {
        state.format = state.wanted_format;
        state.format_wanted = false;
    }
    state.hextile = state.wanted_hextile;
    state.copyrect = state.wanted_copyrect;
    /* Moves the shadow has had and the viewer no longer takes: all of the
     * screen, then. */
    if (!state.copyrect && state.copy_count) {
        state.copy_count = 0;
        mark(0, 0, state.width, SCREEN_HEIGHT, FORCED);
    }
    bool forced = !state.copyrect;
    for (unsigned i = 0; i < state.tiles && !forced; ++i) forced = state.dirty[i] == FORCED;
    for (unsigned i = 0; i < state.scroll_count && !forced; ++i) {
        const struct user_pixel_scroll *s = &state.scrolls[i];
        struct copy *c = &state.copies[state.copy_count++];
        pixel_scroll_boxes(s, &c->from, &c->to);
        for (unsigned n = 0; n < c->to.height; ++n) {
            unsigned row = s->dy > 0 ? c->to.height - 1 - n : n;
            memmove(shadow_row(c->to.x, c->to.y + row), shadow_row(c->from.x, c->from.y + row),
                    (size_t)c->to.width * 4);
        }
    }
    state.scroll_count = 0;
    state.damaged = false;
    state.at = 0;
    state.stage = SCAN;
}

static void update_step(void) {
    if (state.stage == IDLE) {
        if (!state.requested || !state.damaged) return;
        update_begin();
    }
    if (state.stage == SCAN) {
        for (unsigned compared = 0; state.at < state.tiles && compared < STEP_TILES; ++state.at) {
            uint8_t level = state.dirty[state.at];
            if (!level) continue;
            state.dirty[state.at] = CLEAN;
            ++compared;
            if (level == FORCED || tile_differs(state.at)) state.sending[state.at] = level;
        }
        if (state.at < state.tiles) return;
        unsigned rectangles = state.copy_count;
        for (unsigned i = 0; i < state.tiles; ++i)
            if (state.sending[i] &&
                (!state.hextile || !(i % state.columns) || !state.sending[i - 1]))
                ++rectangles;
        if (!rectangles) { /* nothing differed: the request waits on */
            state.stage = IDLE;
            return;
        }
        uint8_t *out = state.send;
        *out++ = 0; /* FramebufferUpdate */
        *out++ = 0;
        out = put16(out, rectangles);
        for (unsigned i = 0; i < state.copy_count; ++i) {
            const struct copy *c = &state.copies[i];
            out = put_rect(out, c->to.x, c->to.y, c->to.width, c->to.height, ENCODING_COPYRECT);
            out = put16(put16(out, c->from.x), c->from.y);
        }
        state.copy_count = 0;
        state.send_length = (unsigned)(out - state.send);
        state.stage = SEND;
        state.at = state.run_end = 0;
        return;
    }
    for (unsigned sent = 0; state.at < state.tiles && sent < STEP_TILES &&
                            SEND_BYTES - state.send_length >= TILE_BYTES_MAX;
         ++state.at) {
        if (!state.sending[state.at]) continue;
        send_tile(state.at);
        state.sending[state.at] = CLEAN;
        ++sent;
    }
    if (state.at == state.tiles) {
        state.stage = IDLE;
        state.requested = state.requested_again;
        state.requested_again = false;
    }
}

/* Input. */

/* The key a keysym's character is on, on the US layout pages are told, and
 * whether it is that key's shifted character: the viewer sends characters,
 * with its own layout, Shift and Caps Lock already applied. */
static unsigned character_key(uint32_t keysym, int *shift) {
    static const char plain[] = "1234567890-=qwertyuiop[]asdfghjkl;'`\\zxcvbnm,./ ",
                      shifted[] = "!@#$%^&*()_+QWERTYUIOP{}ASDFGHJKL:\"~|ZXCVBNM<>? ";
    static const uint8_t codes[] = {2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 16, 17, 18, 19,
                                    20, 21, 22, 23, 24, 25, 26, 27, 30, 31, 32, 33, 34, 35, 36, 37,
                                    38, 39, 40, 41, 43, 44, 45, 46, 47, 48, 49, 50, 51, 52, 53, 57};
    _Static_assert(sizeof(plain) - 1 == sizeof(codes) && sizeof(shifted) == sizeof(plain),
                   "one key a character");
    for (unsigned i = 0; i < sizeof(codes); ++i)
        if (keysym == (uint8_t)plain[i] || keysym == (uint8_t)shifted[i]) {
            *shift = keysym != (uint8_t)plain[i];
            return codes[i];
        }
    return 0;
}

/* A keysym's key, as virtio-input numbers keys (user_input.h); shift: 1 or
 * 0 when the key's character needs Shift so, -1 when Shift is the
 * viewer's. 0 for keys the desktop has none for. */
static unsigned key_code(uint32_t keysym, int *shift) {
    static const struct {
        uint16_t keysym; /* 0xff00 to 0xffff, X11's function keys */
        uint8_t code;
    } keys[] = {{0xff08, 14},  {0xff09, 15},  {0xff0d, 28},  {0xff1b, 1},   {0xff50, 102},
                {0xff51, 105}, {0xff52, 103}, {0xff53, 106}, {0xff54, 108}, {0xff55, 104},
                {0xff56, 109}, {0xff57, 107}, {0xff63, 110}, {0xff8d, 96},  {0xffbe, 59},
                {0xffbf, 60},  {0xffc0, 61},  {0xffc1, 62},  {0xffc2, 63},  {0xffc3, 64},
                {0xffc4, 65},  {0xffc5, 66},  {0xffc6, 67},  {0xffc7, 68},  {0xffc8, 87},
                {0xffc9, 88},  {0xffe1, 42},  {0xffe2, 54},  {0xffe3, 29},  {0xffe4, 97},
                {0xffe7, 125}, {0xffe8, 126}, {0xffe9, 56},  {0xffea, 100}, {0xffeb, 125},
                {0xffec, 126}, {0xffff, 111}};

    *shift = -1;
    if (keysym >= 0x20 && keysym <= 0x7e) return character_key(keysym, shift);
    /* The keypad's digits and signs, as the main keys'. */
    if (keysym >= 0xffaa && keysym <= 0xffb9 && keysym != 0xffac)
        return character_key(keysym - 0xff80, shift);
    for (unsigned i = 0; i < sizeof(keys) / sizeof(*keys); ++i)
        if (keys[i].keysym == keysym) return keys[i].code;
    switch (keysym) {
        case 0xfe20: /* Shift+Tab's own keysym */ *shift = 1; return 15;
        case 0x1008ff11: return 114; /* volume down, up */
        case 0x1008ff13: return 115;
        case 0x1008ff18: return 172; /* Home page */
        case 0x1008ff26: return 158; /* Back */
        default: return 0;
    }
}

static unsigned modifiers(void) {
    const bool *held = state.held;
    return (held[42] || held[54] ? INPUT_SHIFT : 0) | (held[29] || held[97] ? INPUT_CTRL : 0) |
           (held[56] || held[100] ? INPUT_ALT : 0) | (held[125] || held[126] ? INPUT_META : 0);
}

static void key(unsigned code, bool down, int shift) {
    bool was = state.held[code], modifier = code == 42 || code == 54 || code == 29 || code == 97 ||
                                            code == 56 || code == 100 || code == 125 || code == 126;
    /* A release without its press, or a held modifier repeating. */
    if (!code || (!down && !was) || (down && was && modifier)) return;
    state.held[code] = down;
    unsigned held = modifiers();
    if (shift >= 0) held = (held & ~(unsigned)INPUT_SHIFT) | (shift ? INPUT_SHIFT : 0);
    page_host_remote_key(&(struct user_input_event){.type = INPUT_KEY,
                                                    .flags = (down ? INPUT_DOWN : 0) |
                                                             (down && was ? INPUT_REPEAT : 0),
                                                    .modifiers = held,
                                                    .code = code});
}

static void pointer(unsigned buttons, unsigned x, unsigned y) {
    struct pointer_event event = {x < state.width ? x : state.width - 1,
                                  y < SCREEN_HEIGHT ? y : SCREEN_HEIGHT - 1, buttons & 1, false};
    /* Buttons 4 and 5 are the wheel's steps, up and down. */
    unsigned pressed = buttons & ~(unsigned)state.buttons;
    state.buttons = (uint8_t)buttons;
    page_host_remote_pointer(&event, pressed & 8 ? 1 : pressed & 16 ? -1 : 0);
}

/* Connections. */

static void viewer_end(void) {
    for (unsigned code = 1; code < 256; ++code) key(code, false, -1);
    if (state.buttons & 1) page_host_remote_pointer(&(struct pointer_event){.cancelled = true}, 0);
    state.buttons = 0;
    vm_cpu_free(state.shadow, shadow_pages());
    vm_cpu_free(state.received, VIEWER_PAGES);
    state.shadow = 0;
    state.received = 0;
    state.viewer->ring = state.viewer->login;
    state.viewer->size = LOGIN_BYTES;
    state.viewer->head = state.viewer->count = 0;
    state.viewer = 0;
    ip4_addr_set_zero(&state.peer);
}

static void drop(struct client *c) {
    if (c == state.viewer) viewer_end();
    if (c->pcb) {
        tcp_arg(c->pcb, 0);
        tcp_recv(c->pcb, 0);
        tcp_err(c->pcb, 0);
        if (tcp_close(c->pcb) != ERR_OK) tcp_abort(c->pcb);
    }
    c->pcb = 0;
    c->phase = FREE;
}

/* The client knows the password: it is the viewer, in place of the last. */
static void viewer_begin(struct client *c) {
    if (state.viewer) drop(state.viewer);
    state.shadow = vm_cpu_alloc(shadow_pages());
    state.received = vm_cpu_alloc(VIEWER_PAGES);
    if (!state.shadow || !state.received) {
        if (state.shadow) vm_cpu_free(state.shadow, shadow_pages());
        if (state.received) vm_cpu_free(state.received, VIEWER_PAGES);
        state.shadow = 0;
        state.received = 0;
        c->failed = true;
        return;
    }
    /* What came behind the login moves to the viewer's ring. */
    for (unsigned i = 0; i < c->count; ++i)
        state.received[i] = c->login[(c->head + i) % LOGIN_BYTES];
    c->ring = state.received;
    c->size = VIEWER_BYTES;
    c->head = 0;
    state.viewer = c;
    ip4_addr_copy(state.peer, *ip_2_ip4(&c->pcb->remote_ip));
    (void)format_set(&state.format, native_format);
    state.format_wanted = false;
    state.wanted_hextile = state.wanted_copyrect = false;
    state.requested = state.requested_again = false;
    state.stage = IDLE;
    state.scroll_count = state.copy_count = state.send_length = state.send_sent = 0;
    memset(state.sending, CLEAN, sizeof(state.sending));
    memset(state.held, 0, sizeof(state.held));
    state.buttons = 0;
    mark(0, 0, state.width, SCREEN_HEIGHT, FORCED);
    uint8_t init[24 + 4], *out = put16(put16(init, state.width), SCREEN_HEIGHT);
    memcpy(out, native_format, 16);
    out = put32(out + 16, 4);
    memcpy(out, "SOS2", 4);
    reply(c, init, sizeof(init));
    c->phase = MESSAGE;
}

static bool take(struct client *c, uint8_t *out, unsigned length) {
    if (c->count < length) return false;
    for (unsigned i = 0; i < length; ++i) out[i] = c->ring[(c->head + i) % c->size];
    c->head = (c->head + length) % c->size;
    c->count -= length;
    tcp_recved(c->pcb, (u16_t)length);
    return true;
}

/* VNC's check: the challenge's two blocks under DES with the password as the
 * key, each of its bytes' bits in reverse. */
static bool response_right(const struct client *c, const uint8_t *response) {
    uint8_t des_key[8] = {0}, expected[16];
    for (unsigned i = 0; i < 8 && state.password[i]; ++i)
        for (unsigned bit = 0; bit < 8; ++bit)
            if ((uint8_t)state.password[i] >> bit & 1) des_key[i] |= (uint8_t)(0x80 >> bit);
    des_encrypt(des_key, c->challenge, expected);
    des_encrypt(des_key, c->challenge + 8, expected + 8);
    unsigned different = 0;
    for (unsigned i = 0; i < 16; ++i) different |= expected[i] ^ response[i];
    return !different;
}

/* The client's next message, or handshake step, once all of it has come;
 * false when there is none to act on yet. */
static bool message(struct client *c) {
    static const uint8_t sizes[] = {20, 0, 4, 10, 8, 6, 8}; /* by message type */
    /* SecurityResult for a wrong password; RFB 3.8 adds why. */
    static const uint8_t wrong[] = {0,   0,   0,   1,   0,   0,   0,   14,  'W', 'r', 'o',
                                    'n', 'g', ' ', 'p', 'a', 's', 's', 'w', 'o', 'r', 'd'};
    uint8_t b[20];
    if (c->skip) {
        unsigned length = c->skip < c->count ? c->skip : c->count;
        if (length > UINT16_MAX) length = UINT16_MAX; /* tcp_recved's most */
        c->head = (c->head + length) % c->size;
        c->count -= length;
        c->skip -= length;
        tcp_recved(c->pcb, (u16_t)length);
        return length != 0;
    }
    switch (c->phase) {
        case VERSION:
            if (!take(c, b, 12)) return false;
            if (memcmp(b, "RFB 003.", 8) || b[11] != '\n') {
                c->failed = true;
                return false;
            }
            c->minor = (b[8] - '0') * 100u + (b[9] - '0') * 10u + (b[10] - '0');
            if (c->minor < 7) { /* 3.3: the server names the one security type */
                reply(c, (const uint8_t[]){0, 0, 0, 2}, 4);
                c->phase = CHALLENGE;
            } else {
                reply(c, (const uint8_t[]){1, 2}, 2);
                c->phase = SECURITY;
            }
            return true;
        case SECURITY:
            if (!take(c, b, 1)) return false;
            if (b[0] != 2) c->failed = true;
            else c->phase = CHALLENGE;
            return true;
        case CHALLENGE: {
            /* At boot the password can be ready before the next random
             * words. Wait within this connection's handshake deadline. */
            uint32_t words[4];
            if (!network_random_words(words, 4)) return false;
            memcpy(c->challenge, words, sizeof(c->challenge));
            reply(c, c->challenge, sizeof(c->challenge));
            c->phase = RESPONSE;
            return true;
        }
        case RESPONSE:
            if (!take(c, b, 16)) return false;
            if (response_right(c, b)) {
                reply(c, (const uint8_t[]){0, 0, 0, 0}, 4);
                c->phase = CLIENT_INIT;
                return true;
            }
            /* The reply goes out before the close. */
            reply(c, wrong, c->minor >= 8 ? sizeof(wrong) : 4);
            state.refused_until = state.now + REFUSAL_US;
            c->failed = true;
            return false;
        case CLIENT_INIT:
            if (!take(c, b, 1)) return false;
            viewer_begin(c);
            return true;
        case ENCODINGS:
            if (!take(c, b, 4)) return false;
            if (get32(b) == ENCODING_HEXTILE) state.reading_hextile = true;
            if (get32(b) == ENCODING_COPYRECT) state.reading_copyrect = true;
            if (!--c->encodings) {
                state.wanted_hextile = state.reading_hextile;
                state.wanted_copyrect = state.reading_copyrect;
                c->phase = MESSAGE;
            }
            return true;
        case MESSAGE: break;
        default: return false;
    }
    if (!c->count) return false;
    unsigned type = c->ring[c->head];
    if (type >= sizeof(sizes) || !sizes[type]) {
        c->failed = true;
        return false;
    }
    if (!take(c, b, sizes[type])) return false;
    switch (type) {
        case 0: /* SetPixelFormat */
            if (!format_set(&state.wanted_format, b + 4)) c->failed = true;
            state.format_wanted = true;
            break;
        case 2: /* SetEncodings */
            state.reading_hextile = state.reading_copyrect = false;
            c->encodings = get16(b + 2);
            if (c->encodings) c->phase = ENCODINGS;
            else state.wanted_hextile = state.wanted_copyrect = false;
            break;
        case 3: /* FramebufferUpdateRequest; not incremental: the region whole */
            if (!b[1]) mark(get16(b + 2), get16(b + 4), get16(b + 6), get16(b + 8), FORCED);
            /* A move still to send may take pixels from that region, which
             * the viewer no longer has: all of the screen, then. */
            if (!b[1] && state.copy_count) mark(0, 0, state.width, SCREEN_HEIGHT, FORCED);
            if (state.stage == IDLE) state.requested = true;
            else state.requested_again = true;
            break;
        case 4: { /* KeyEvent */
            int shift;
            unsigned code = key_code(get32(b + 4), &shift);
            key(code, b[1] != 0, shift);
            break;
        }
        case 5: /* PointerEvent */ pointer(b[1], get16(b + 2), get16(b + 4)); break;
        default: /* ClientCutText: the desktop has no clipboard */ c->skip = get32(b + 4); break;
    }
    return true;
}

static err_t received(void *argument, struct tcp_pcb *pcb, struct pbuf *p, err_t error) {
    (void)pcb;
    struct client *c = argument;
    if (!p || error != ERR_OK) { /* closed by the client */
        if (p) pbuf_free(p);
        c->failed = true;
        return ERR_OK;
    }
    /* The viewer's ring has room for all its window lets through. A login's
     * has for any login: lwIP keeps what does not fit and offers it again,
     * until the client is dropped for the time it took. */
    if (p->tot_len > c->size - c->count) return ERR_MEM;
    unsigned tail = (c->head + c->count) % c->size, first = c->size - tail;
    if (first > p->tot_len) first = p->tot_len;
    pbuf_copy_partial(p, c->ring + tail, (u16_t)first, 0);
    pbuf_copy_partial(p, c->ring, (u16_t)(p->tot_len - first), (u16_t)first);
    c->count += p->tot_len;
    pbuf_free(p);
    return ERR_OK;
}

static void lost(void *argument, err_t error) {
    (void)error;
    struct client *c = argument;
    c->pcb = 0; /* lwIP has freed it */
    c->failed = true;
}

/* A connection, taken from the device's own subnet while a place is free
 * and no wrong password is being sat out; lwIP aborts one refused. */
static err_t accepted(void *argument, struct tcp_pcb *pcb, err_t error) {
    (void)argument;
    if (error != ERR_OK || !pcb) return ERR_VAL;
    struct client *c = 0;
    for (unsigned i = 0; i < CLIENTS && !c; ++i)
        if (state.clients[i].phase == FREE) c = &state.clients[i];
    const struct netif *interface = netif_default;
    if (!remote_desktop_password()[0] || !c || !interface || state.now < state.refused_until ||
        !ip4_addr_net_eq(ip_2_ip4(&pcb->remote_ip), netif_ip4_addr(interface),
                         netif_ip4_netmask(interface)))
        return ERR_MEM;
    c->pcb = pcb;
    c->phase = VERSION;
    c->failed = false;
    c->deadline = state.now + HANDSHAKE_US;
    c->ring = c->login;
    c->size = LOGIN_BYTES;
    c->head = c->count = c->skip = c->encodings = 0;
    tcp_arg(pcb, c);
    tcp_recv(pcb, received);
    tcp_err(pcb, lost);
    tcp_nagle_disable(pcb);
    /* A viewer that vanished gives its place and its shadow back. */
    ip_set_option(pcb, SOF_KEEPALIVE);
    pcb->keep_idle = KEEPALIVE_IDLE_MS;
    pcb->keep_intvl = KEEPALIVE_INTERVAL_MS;
    pcb->keep_cnt = KEEPALIVE_COUNT;
    reply(c, "RFB 003.008\n", 12);
    return ERR_OK;
}

static void listen(void) {
    struct tcp_pcb *pcb = tcp_new_ip_type(IPADDR_TYPE_V4);
    if (!pcb) return; /* tried again at the next poll */
    /* Turned off and on again: the last viewer's closed connection still
     * holds the port for two minutes. Connections inherit the option. */
    ip_set_option(pcb, SOF_REUSEADDR);
    if (tcp_bind(pcb, IP_ANY_TYPE, REMOTE_DESKTOP_PORT) != ERR_OK ||
        !(state.listener = tcp_listen(pcb))) {
        (void)tcp_close(pcb);
        return;
    }
    tcp_accept(state.listener, accepted);
}

static bool generate_password(void) {
    /* Eight characters from 27 letters and digits that read distinctly
     * on the desktop. Each 16-bit draw selects one character. */
    uint32_t words[REMOTE_PASSWORD_MAX / 2];
    if (!network_random_words(words, REMOTE_PASSWORD_MAX / 2)) return false;
    for (unsigned i = 0; i < REMOTE_PASSWORD_MAX; ++i) {
        unsigned draw = words[i / 2] >> (16 * (i & 1)) & 0xffff;
        state.password[i] = password_characters[draw * (sizeof(password_characters) - 1) >> 16];
    }
    state.password[REMOTE_PASSWORD_MAX] = 0;
    return true;
}

bool remote_desktop_settings_pending(void) {
    return state.on &&
           (state.password_state == LOAD_PASSWORD || state.password_state == SAVE_PASSWORD) &&
           loop_time_us() >= state.password_retry;
}

/* The I/O worker also rechecks before saving: a valid password can be
 * provisioned while generation waits for entropy or a write is retried. */
void remote_desktop_settings_service(void) {
    bool saving = state.password_state == SAVE_PASSWORD;
    if (!saving && state.password_state != LOAD_PASSWORD) return;
    char stored[REMOTE_PASSWORD_MAX];
    int size = fs_settings_read(FS_SETTING_VNC, stored, sizeof(stored));
    if (size < 0 && size != USER_ENOENT && size != USER_EFBIG) goto retry;

    bool valid = size == REMOTE_PASSWORD_MAX;
    for (unsigned i = 0; valid && i < sizeof(stored); ++i)
        valid = memchr(password_characters, stored[i], sizeof(password_characters) - 1);
    if (valid && (!saving || memcmp(stored, state.password, sizeof(stored)))) {
        memcpy(state.password, stored, sizeof(stored));
        state.password[sizeof(stored)] = 0;
    } else if (!saving) {
        state.password_state = GENERATE_PASSWORD;
        return;
    } else if (fs_settings_write(FS_SETTING_VNC, state.password, sizeof(stored))) {
        /* A failed device sync can leave our own candidate readable in cache.
         * Retry the save before showing it or accepting a viewer. */
        goto retry;
    }
    state.password_state = PASSWORD_READY;
    page_host_redraw();
    return;

retry:
    state.password_retry = loop_time_us() + PASSWORD_RETRY_US;
}

void remote_desktop_poll(uint64_t now, bool addressed) {
    if (!state.desktop) return;
    state.now = now;
    if (state.on && state.password_state == GENERATE_PASSWORD && generate_password()) {
        state.password_state = fs_persistent_ready() ? SAVE_PASSWORD : PASSWORD_READY;
        if (state.password_state == PASSWORD_READY) page_host_redraw();
    }
    bool enabled = remote_desktop_password()[0] != 0;
    if (enabled && !state.listener) listen();
    if (!enabled && state.listener) {
        (void)tcp_close(state.listener);
        state.listener = 0;
    }
    for (unsigned i = 0; i < CLIENTS; ++i) {
        struct client *c = &state.clients[i];
        if (c->phase == FREE) continue;
        bool waited = c != state.viewer && now >= c->deadline;
        for (unsigned n = 0; n < STEP_MESSAGES && enabled && addressed && !waited &&
                             !c->failed && message(c);
             ++n) { }
        if (!enabled || !addressed || waited || c->failed) drop(c);
    }
    if (state.viewer) {
        flush();
        if (!state.send_length) {
            update_step();
            flush();
        }
    }
    /* The desktop's status line tells the viewer's address. */
    if (state.peer.addr != state.shown_peer.addr) {
        state.shown_peer = state.peer;
        if (state.on) page_host_redraw();
    }
}

/* Turning on and off; the poll opens and closes the port and drops the
 * viewer, who may be the one pressing the button. */

static char *address_text(char *out, const ip4_addr_t *address) {
    for (unsigned i = 0; i < 4; ++i) {
        out = decimal(out, ip4_addr_get_byte(address, i));
        if (i < 3) *out++ = '.';
    }
    *out = 0;
    return out;
}

const char *remote_desktop_password(void) {
    return state.on && state.password_state == PASSWORD_READY ? state.password : "";
}

bool remote_desktop_status(char out[REMOTE_STATUS_MAX]) {
    if (!state.on || ip4_addr_isany_val(state.shown_peer)) return false;
    address_text(stpcpy(out, "REMOTE IN USE FROM "), &state.shown_peer);
    return true;
}

bool remote_desktop_on(void) { return state.on; }

bool remote_desktop_viewing(void) { return state.viewer != 0; }

bool remote_desktop_set(bool on) {
    if (!state.desktop) return !on;
    if (!on) {
        /* The poll owns the close. A quick off/on still ends these sessions. */
        for (unsigned i = 0; i < CLIENTS; ++i) state.clients[i].failed = true;
    }
    state.on = on;
    return true;
}

void remote_desktop_boot(const char *bootargs) {
    if (!state.desktop) return;
    if (boot_argument_copy(bootargs, "sos2.remote=", state.password, sizeof(state.password))) {
        if (!state.password[0]) panic("invalid sos2.remote boot argument");
        state.password_state = PASSWORD_READY;
    } else {
        state.password_state = fs_persistent_ready() ? LOAD_PASSWORD : GENERATE_PASSWORD;
    }
    state.on = true;
    page_host_redraw();
}

void remote_desktop_init(const struct framebuffer *desktop) {
    memset(&state, 0, sizeof(state));
    if (!desktop || desktop->format != PIXEL_XRGB8888 || desktop->turned ||
        desktop->height != SCREEN_HEIGHT || !desktop->width || desktop->width > WEB_WIDTH_MAX ||
        desktop->stride != desktop->width * 4)
        return;
    state.desktop = desktop;
    state.width = desktop->width;
    state.columns = (state.width + TILE - 1) / TILE;
    state.tiles = state.columns * ROWS;
}
