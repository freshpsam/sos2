#include "remote_desktop.h"
#include "telnet.h"
#include "board.h"
#include "deflate.h"
#include "display.h"
#include "file_server.h"
#include "jpeg.h"
#include "network.h"
#include "network_server.h"
#include "page_host.h"
#include "pixel_frame.h"
#include "platform.h"
#include "vm.h"

/* The VNC server (remote_desktop.h). CPU 0 runs the protocol in the network
 * poll.
 *
 * The display's damage says which 16-pixel tiles to compare with the
 * viewer's copy (the shadow). Merge changed tiles into rectangles and
 * copy each to the shadow as it goes. Where possible, scroll the shadow
 * first and send a CopyRect ahead of the newly exposed pixels.
 *
 * Use the viewer's first choice among Tight, ZRLE and Hextile, with raw
 * as the fallback. Tight sends fills, palettes or pixels, and JPEG for
 * photographic areas when the viewer requests a quality and accepts
 * 24-bit colour. ZRLE (RFC 6143 7.7.6) sends 64-pixel tiles as fills,
 * packed palettes, palette runs or pixels. The two zlib streams share
 * the compressor's memory.
 *
 * Batch small rectangles before handing them to TCP. While an update has
 * work, CPU 0 keeps polling (network_poll_deadline). Each poll encodes
 * until its POLL_US budget runs out or the send buffer fills. */
enum {
    TILE = 16,
    ZRLE_TILE = 64,
    ZRLE_SPAN = ZRLE_TILE / TILE,
    /* The desktop's composition at most (include/board.h), whose sides are
     * at least USER_SURFACE_WIDTH_MIN and SCREEN_HEIGHT pixels: its tiles,
     * whole or cut at its edges. */
    TILES_MAX = SOS2_DESKTOP_PIXELS / (TILE * TILE) +
                SOS2_DESKTOP_PIXELS / (USER_SURFACE_WIDTH_MIN * TILE) +
                SOS2_DESKTOP_PIXELS / (SCREEN_HEIGHT * TILE) + 1,
    /* Tiles compared, or sent as Hextile, per step. */
    STEP_TILES = 128,
    POLL_US = 3000,
    STEP_MESSAGES = 64,
    /* A viewer and one more connection, which becomes the viewer once its
     * handshake ends. */
    CLIENTS = 2,
    /* A connection's received bytes: its handshake's, then, as the kernel's
     * sockets hold theirs (network.c), all that TCP's window lets a viewer
     * send before the poll reads it, so that none is refused: lwIP offers
     * refused bytes again only four times a second. */
    HANDSHAKE_BYTES = 4096,
    VIEWER_BYTES = TCP_WND,
    VIEWER_PAGES = (VIEWER_BYTES + PAGE_SIZE - 1) / PAGE_SIZE,
    /* Tight limits rectangles to 2048 pixels across. A JPEG header costs
     * about 600 bytes, so bridge small gaps and keep small photos lossless.
     * Only separate large fills to avoid splitting text at spaces. */
    RUN_TILES_MAX = 2048 / TILE,
    PHOTO_GAP = 2,
    PHOTO_MIN_TILES = 6,
    SOLID_MIN_TILES = 4,
    JPEG_MAX_ROWS = 16,
    JPEG_MAX_TILES = 1024,
    RAW_RECT_BYTES = 65536,
    /* A Tight/ZRLE rectangle's worst-case size in state.send. */
    COMPACT_MAX = 3,
    TIGHT_BYTES_MAX = 12 + 3 + 256 * 4 + COMPACT_MAX + DEFLATE_PIECE_MAX + DEFLATE_SLACK,
    /* Coalesce small rectangles up to FLUSH_CHUNK before handing to TCP. */
    FLUSH_CHUNK = 16 * 1024,
    /* What waits to go, as much as TCP's own buffer holds (room), and one
     * worst-case rectangle after it. */
    SEND_BYTES = TCP_SND_BUF + TIGHT_BYTES_MAX,
    SEND_PAGES = (SEND_BYTES + PAGE_SIZE - 1) / PAGE_SIZE,
    DEFLATE_PAGES = (DEFLATE_MEMORY + PAGE_SIZE - 1) / PAGE_SIZE,
    SCROLLS = 4,
    /* Palette colour lookup hash table of 2^SLOT_BITS entries. */
    SLOT_BITS = 10,
    HANDSHAKE_US = 10000000
};

_Static_assert(RUN_TILES_MAX * TILE * TILE * 4 <= DEFLATE_PIECE_MAX, "a row run must fit a piece");

enum {
    ENCODING_RAW = 0,
    ENCODING_COPYRECT = 1,
    ENCODING_HEXTILE = 5,
    ENCODING_TIGHT = 7,
    ENCODING_ZRLE = 16,
    /* Tight's JPEG quality levels 0 to 9, from this pseudo-encoding up. */
    ENCODING_QUALITY = -32,
    ENCODING_LASTRECT = -224,
    ENCODING_FENCE = -312,
    ENCODING_CONTINUOUS = -313
};

/* Tight's control byte, its palette filter, and its least data to deflate. */
enum {
    TIGHT_FILTER = 0x40,
    TIGHT_FILL = 0x80,
    TIGHT_JPEG = 0x90,
    TIGHT_PALETTE = 1,
    TIGHT_DEFLATED = 12
};

/* TightVNC's JPEG qualities for the levels. */
static const uint8_t jpeg_qualities[10] = {5, 10, 15, 25, 37, 50, 60, 70, 75, 80};

enum {
    HEXTILE_RAW = 1,
    HEXTILE_BACKGROUND = 2,
    HEXTILE_FOREGROUND = 4,
    HEXTILE_SUBRECTS = 8,
    HEXTILE_COLOURED = 16
};

enum {
    FENCE_BLOCK_BEFORE = 1,
    FENCE_BLOCK_AFTER = 2,
    FENCE_SYNC_NEXT = 4,
    FENCE_REQUEST = 0x80000000u
};

/* Tile state in dirty[] and sending[]. */
enum {
    CLEAN = 0,
    DIRTY = 1,
    FORCED = 2,
    LEVEL = 3,
    SOLID = 4,
    PHOTO = 8,
    PLANNED = 16,
    USE_JPEG = 32
};

enum phase { FREE, VERSION, SECURITY, CLIENT_INIT, MESSAGE, ENCODINGS };

struct client {
    struct tcp_pcb *pcb;
    enum phase phase;
    unsigned minor; /* RFB 3.3, 3.7 or 3.8 */
    bool failed;    /* closed, lost or wrong: the poll drops it */
    uint64_t deadline;
    /* The received bytes' ring: handshake, or the viewer's (state.received). */
    uint8_t *ring;
    unsigned size, head, count;
    unsigned skip;      /* bytes of a message to pass over */
    unsigned encodings; /* of SetEncodings, still to come */
    uint8_t handshake[HANDSHAKE_BYTES];
};

enum cpixel_mode { CPIXEL_FULL, CPIXEL_LOW3, CPIXEL_HIGH3 };

/* The viewer's pixels: each channel's value at its place, by the desktop's
 * 8-bit one. */
struct format {
    unsigned bytes;  /* a pixel's: 1, 2 or 4 */
    unsigned cbytes; /* ZRLE CPIXEL's: 1, 2, 3 or 4 */
    enum cpixel_mode cpixel;
    bool big, native;
    bool tpixel; /* 32 bits of depth 24: Tight sends red, green, blue bytes, or JPEG */
    uint32_t red[256], green[256], blue[256];
};

struct copy {
    struct user_surface_rect from, to;
};

struct tile {
    unsigned x, y, width, height;
};

/* How tiles go: Tight, ZRLE, Hextile or raw (-1 while SetEncodings has named
 * no compressed one yet), Tight's JPEG level or -1, and optional extensions. */
struct encodings {
    int encoding, quality;
    bool copyrect, lastrect, fence, continuous;
};

static struct {
    const struct framebuffer *desktop;
    unsigned width, height, columns, rows, tiles;
    bool on;
    struct tcp_pcb *listener;
    uint64_t now;
    struct client clients[CLIENTS];
    /* The viewer's address, and what the desktop last told of it. */
    ip4_addr_t peer, shown_peer;

    struct client *viewer;
    uint32_t *shadow;
    uint8_t *received;
    /* In use, and as the viewer last asked, taken when the next update
     * starts: one in the making keeps its format and encodings. Reading: a
     * SetEncodings message's so far. */
    struct format format, wanted_format;
    bool format_wanted;
    struct encodings current, wanted, reading;
    bool jpeg; /* the update may send JPEG */
    bool requested, requested_again, damaged;
    bool continuous, continuous_announced, send_eocu, refreshing;
    /* The subscription, a one-off refresh during it, and the area of the
     * update already being scanned or sent. */
    struct tile region, refresh, area;
    bool fence_announced, more_messages;
    enum { NO_FENCE, WAIT_NEXT, SEND_FENCE, FLUSH_FENCE } fence;
    uint32_t fence_flags;
    uint8_t fence_len, fence_payload[64];
    struct deflate deflate;
    int deflate_owner; /* 0, ENCODING_TIGHT or ENCODING_ZRLE */
    bool zrle_started; /* ZRLE has one zlib header for the entire connection */
    bool tight_reset;  /* reset Tight stream 0 on next deflated rectangle */
    struct jpeg_quality jpeg_quality;
    /* Palette lookup: colour to index + 1, by hash. */
    uint16_t slots[1 << SLOT_BITS];

    enum { IDLE, SCAN, SEND } stage;

    unsigned at, sub_x, sub_y;
    /* Scrolls to come, and those the shadow has had whose CopyRects wait for
     * the update's first bytes; SCROLLS in all. */
    struct user_surface_scroll scrolls[SCROLLS];
    struct copy copies[SCROLLS];
    unsigned scroll_count, copy_count;
    uint8_t dirty[TILES_MAX], sending[TILES_MAX];
    /* Dimensions in tiles, stored at each rectangle's top-left tile. */
    struct {
        uint8_t width, height;
    } boxes[TILES_MAX];
    /* The viewer's keys and button, as last sent on. */
    bool held[256];
    uint8_t buttons;
    uint8_t *send;
    unsigned send_length, send_sent;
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
    return (unsigned)(((size_t)state.width * state.height * 4 + PAGE_SIZE - 1) / PAGE_SIZE);
}

unsigned remote_desktop_held_pages(void) {
    return state.viewer ? shadow_pages() + VIEWER_PAGES + SEND_PAGES + DEFLATE_PAGES : 0;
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
    f->tpixel = bits == 32 && p[1] == 24 && maxima[0] == 255 && maxima[1] == 255 &&
                maxima[2] == 255;
    uint32_t mask = (uint32_t)maxima[0] << p[10] | (uint32_t)maxima[1] << p[11] |
                    (uint32_t)maxima[2] << p[12];
    if (bits == 32 && p[1] <= 24 && !(mask & 0xff000000u)) {
        f->cpixel = CPIXEL_LOW3;
        f->cbytes = 3;
    } else if (bits == 32 && p[1] <= 24 && !(mask & 0x000000ffu)) {
        f->cpixel = CPIXEL_HIGH3;
        f->cbytes = 3;
    } else {
        f->cpixel = CPIXEL_FULL;
        f->cbytes = f->bytes;
    }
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
        out[0] = (uint8_t)v;
        out[1] = (uint8_t)(v >> 8);
        out[2] = (uint8_t)(v >> 16);
        out[3] = (uint8_t)(v >> 24);
        out += 4;
    }
    return out;
}

static uint8_t *put_cpixel(uint8_t *out, uint32_t rgb) {
    const struct format *f = &state.format;
    if (f->native) {
        out[0] = (uint8_t)rgb;
        out[1] = (uint8_t)(rgb >> 8);
        out[2] = (uint8_t)(rgb >> 16);
        return out + 3;
    }
    if (f->cpixel == CPIXEL_FULL) return put_pixel(out, rgb);
    uint32_t v = f->red[rgb >> 16 & 255] | f->green[rgb >> 8 & 255] | f->blue[rgb & 255];
    if (f->cpixel == CPIXEL_LOW3) {
        if (f->big) {
            out[0] = (uint8_t)(v >> 16);
            out[1] = (uint8_t)(v >> 8);
            out[2] = (uint8_t)v;
        } else {
            out[0] = (uint8_t)v;
            out[1] = (uint8_t)(v >> 8);
            out[2] = (uint8_t)(v >> 16);
        }
    } else if (f->big) {
        out[0] = (uint8_t)(v >> 24);
        out[1] = (uint8_t)(v >> 16);
        out[2] = (uint8_t)(v >> 8);
    } else {
        out[0] = (uint8_t)(v >> 8);
        out[1] = (uint8_t)(v >> 16);
        out[2] = (uint8_t)(v >> 24);
    }
    return out + 3;
}

/* Damage. */

static struct tile screen(void) { return (struct tile){0, 0, state.width, state.height}; }

static struct tile intersect(struct tile a, struct tile b) {
    unsigned x = a.x > b.x ? a.x : b.x, y = a.y > b.y ? a.y : b.y;
    unsigned right = a.x + a.width, bottom = a.y + a.height;
    if (right > b.x + b.width) right = b.x + b.width;
    if (bottom > b.y + b.height) bottom = b.y + b.height;
    if (right <= x || bottom <= y) return (struct tile){0};
    return (struct tile){x, y, right - x, bottom - y};
}

static struct tile request_area(const uint8_t *b) {
    return intersect((struct tile){get16(b + 2), get16(b + 4), get16(b + 6), get16(b + 8)},
                     screen());
}

static bool whole_screen(struct tile t) {
    return t.width == state.width && t.height == state.height;
}

static void mark(unsigned x, unsigned y, unsigned width, unsigned height, uint8_t level) {
    if (x >= state.width || y >= state.height || !width || !height) return;
    if (width > state.width - x) width = state.width - x;
    if (height > state.height - y) height = state.height - y;
    for (unsigned row = y / TILE; row <= (y + height - 1) / TILE; ++row)
        for (unsigned column = x / TILE; column <= (x + width - 1) / TILE; ++column) {
            uint8_t *tile = &state.dirty[row * state.columns + column];
            if (*tile < level) *tile = level;
        }
    state.damaged = true;
}

/* A non-incremental request needs another update only for pixels the
 * current update won't read fresh. Tiles ahead of the scan can join it. */
static bool mark_forced(struct tile r) {
    if (!r.width) return false;
    bool later = false;
    for (unsigned row = r.y / TILE; row <= (r.y + r.height - 1) / TILE; ++row)
        for (unsigned column = r.x / TILE; column <= (r.x + r.width - 1) / TILE; ++column) {
            unsigned i = row * state.columns + column;
            if (state.sending[i]) continue;
            state.dirty[i] = FORCED;
            if (state.stage != SCAN || i < state.at) later = true;
        }
    if (later) state.damaged = true;
    return later;
}

void remote_desktop_damage(const struct framebuffer *source, unsigned x, unsigned y, unsigned width,
                           unsigned height) {
    if (state.viewer && source == state.desktop) mark(x, y, width, height, DIRTY);
}

/* The compared tiles go back to be compared again. */
static void scan_again(void) {
    for (unsigned i = 0; i < state.tiles; ++i) {
        uint8_t level = state.sending[i] & LEVEL;
        if (state.dirty[i] < level) state.dirty[i] = level;
        state.sending[i] = CLEAN;
    }
    state.stage = IDLE;
    state.damaged = true;
}

void remote_desktop_scroll(const struct user_surface_scroll *scroll, unsigned top) {
    if (!state.viewer || top >= state.height || scroll->rect.y >= state.height - top) return;
    struct user_surface_scroll s = *scroll;
    s.rect.y += top;
    if (!pixel_scroll_valid(&s, state.width, state.height)) return;
    /* The desktop holds the scrolled pixels now, the display's damage for
     * them comes over the next turns: an update started between the two
     * would send the move without the strip it exposed. */
    mark(s.rect.x, s.rect.y, s.rect.width, s.rect.height, DIRTY);
    if (!state.wanted.copyrect) return;
    if (state.scroll_count) {
        struct user_surface_scroll *last = &state.scrolls[state.scroll_count - 1];
        if (last->rect.x == s.rect.x && last->rect.y == s.rect.y &&
            last->rect.width == s.rect.width && last->rect.height == s.rect.height) {
            int64_t dx = (int64_t)last->dx + s.dx, dy = (int64_t)last->dy + s.dy;
            if ((!dx && !dy) || dx <= -(int64_t)s.rect.width || dx >= (int64_t)s.rect.width ||
                dy <= -(int64_t)s.rect.height || dy >= (int64_t)s.rect.height)
                --state.scroll_count;
            else {
                last->dx = (int32_t)dx;
                last->dy = (int32_t)dy;
            }
            if (state.stage == SCAN && state.current.copyrect) scan_again();
            return;
        }
    }
    if (state.scroll_count + state.copy_count == SCROLLS) return;
    state.scrolls[state.scroll_count++] = s;
    /* Tiles found changed before the move may be the moved ones. */
    if (state.stage == SCAN && state.current.copyrect) scan_again();
}

/* Sending. */

static void reply(struct client *c, const void *bytes, unsigned length) {
    if (c->failed || !c->pcb) return;
    if (tcp_write(c->pcb, bytes, (u16_t)length, TCP_WRITE_FLAG_COPY) != ERR_OK) c->failed = true;
    else (void)tcp_output(c->pcb);
}

static void flush(void) {
    struct client *c = state.viewer;
    if (!c || c->failed || !c->pcb || state.send_sent == state.send_length) return;
    int sent =
        network_send(c->pcb, state.send + state.send_sent, state.send_length - state.send_sent);
    if (sent < 0) {
        c->failed = true;
        return;
    }
    state.send_sent += (unsigned)sent;
    if (state.send_sent == state.send_length) {
        state.send_sent = state.send_length = 0;
        if (state.fence == FLUSH_FENCE) {
            state.fence = NO_FENCE;
            state.more_messages |= c->count != 0;
        }
    } else if (state.send_sent >= FLUSH_CHUNK ||
               (state.send_length > TCP_SND_BUF && state.send_sent > 0)) {
        unsigned left = state.send_length - state.send_sent;
        memmove(state.send, state.send + state.send_sent, left);
        state.send_length = left;
        state.send_sent = 0;
    }
}

static struct tile tile_box(unsigned col, unsigned row, unsigned w_tiles, unsigned h_tiles) {
    return intersect((struct tile){col * TILE, row * TILE, w_tiles * TILE, h_tiles * TILE},
                     state.area);
}

static bool rect_differs(struct tile t) {
    for (unsigned row = 0; row < t.height; ++row) {
        const uint32_t *d = desktop_row(t.x, t.y + row);
        const uint32_t *s = shadow_row(t.x, t.y + row);
        unsigned x = 0;
        for (; x + 4 <= t.width; x += 4)
            if (((d[x] ^ s[x]) | (d[x + 1] ^ s[x + 1]) | (d[x + 2] ^ s[x + 2]) |
                 (d[x + 3] ^ s[x + 3])) &
                0xffffffu)
                return true;
        for (; x < t.width; ++x)
            if ((d[x] ^ s[x]) & 0xffffffu) return true;
    }
    return false;
}

/* Single-pass inspection of a tile to send (Tight only): detects whether it
 * is a single solid colour and, when JPEG is enabled, whether it looks
 * photographic (under 40% of its pixels equal both their left and top
 * neighbours — text and UI backgrounds match both, while photographs, scaled
 * images and smooth gradients do not). Exits as soon as both outcomes are
 * settled. */
static uint8_t classify_tile(struct tile t, uint8_t level, bool check_photo) {
    uint32_t first = *desktop_row(t.x, t.y) & 0xffffffu;
    bool solid = true;
    unsigned same = 0;
    unsigned total = t.width > 1 && t.height > 1 ? (t.width - 1) * (t.height - 1) : 0;
    unsigned enough = 2 * total;
    bool maybe_photo = check_photo && total >= 16;
    const uint32_t *prev = 0;
    for (unsigned row = 0; row < t.height; ++row) {
        const uint32_t *pixels = desktop_row(t.x, t.y + row);
        if (solid) {
            for (unsigned x = 0; x < t.width; ++x)
                if ((pixels[x] & 0xffffffu) != first) {
                    solid = false;
                    break;
                }
            if (!solid && !maybe_photo) return level;
        }
        if (maybe_photo && prev) {
            for (unsigned x = 1; x < t.width; ++x) {
                uint32_t p = pixels[x] & 0xffffffu;
                same += p == (pixels[x - 1] & 0xffffffu) && p == (prev[x] & 0xffffffu);
            }
            if (5 * same >= enough) {
                maybe_photo = false;
                if (!solid) return level;
            }
        }
        prev = pixels;
    }
    return (uint8_t)(level | (solid ? SOLID : 0) | (!solid && maybe_photo ? PHOTO : 0));
}

static bool rect_is_solid(struct tile r, uint32_t *colour) {
    uint32_t first = *desktop_row(r.x, r.y) & 0xffffffu;
    for (unsigned row = 0; row < r.height; ++row) {
        const uint32_t *p = desktop_row(r.x, r.y + row);
        for (unsigned x = 0; x < r.width; ++x)
            if ((p[x] & 0xffffffu) != first) return false;
    }
    *colour = first;
    return true;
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

/* Whether another worst-case rectangle fits in state.send while keeping
 * queued bytes within TCP_SND_BUF. */
static bool room(void) { return state.send_length <= TCP_SND_BUF; }

static void claim_box(unsigned c0, unsigned r0, unsigned w, unsigned h, uint8_t extra) {
    unsigned cols = state.columns;
    for (unsigned dy = 0; dy < h; ++dy)
        for (unsigned dx = 0; dx < w; ++dx)
            state.sending[(r0 + dy) * cols + c0 + dx] |= PLANNED;
    state.sending[r0 * cols + c0] |= extra;
    state.boxes[r0 * cols + c0].width = (uint8_t)w;
    state.boxes[r0 * cols + c0].height = (uint8_t)h;
}

static void clear_box(unsigned c0, unsigned r0, unsigned w, unsigned h) {
    unsigned cols = state.columns;
    for (unsigned dy = 0; dy < h; ++dy)
        for (unsigned dx = 0; dx < w; ++dx)
            state.sending[(r0 + dy) * cols + c0 + dx] = CLEAN;
}

static void bridge_photos(void) {
    unsigned cols = state.columns, rows = state.rows;
    /* Horizontal bridge across up to PHOTO_GAP non-solid tiles. */
    for (unsigned r = 0; r < rows; ++r) {
        uint8_t *s = state.sending + r * cols;
        for (unsigned c = 0, last = UINT32_MAX; c < cols; ++c) {
            if (!s[c] || (s[c] & SOLID)) last = UINT32_MAX;
            else if (s[c] & PHOTO) {
                if (last != UINT32_MAX && c - last <= PHOTO_GAP + 1)
                    for (unsigned k = last + 1; k < c; ++k) s[k] |= PHOTO;
                last = c;
            }
        }
    }
    /* Vertical 1-row bridge so thin horizontal overlays don't split JPEGs. */
    for (unsigned r = 1; r + 1 < rows; ++r)
        for (unsigned c = 0; c < cols; ++c) {
            unsigned i = r * cols + c;
            if (state.sending[i] && !(state.sending[i] & (SOLID | PHOTO)) &&
                (state.sending[i - cols] & PHOTO) && (state.sending[i + cols] & PHOTO))
                state.sending[i] |= PHOTO;
        }
}

static bool tile_matches(unsigned c, unsigned r, uint8_t kind, uint32_t colour) {
    uint8_t flags = state.sending[r * state.columns + c];
    if (!flags || (flags & PLANNED)) return false;
    if (!kind) return true;
    if (!(flags & kind)) return false;
    return kind != SOLID || (*desktop_row(c * TILE, r * TILE) & 0xffffffu) == colour;
}

/* Grow each unclaimed rectangle across, then down. Tight can reserve
 * photos and same-colour fills first. A zero kind takes all remaining
 * tiles. The dimensions in boxes[] are each one byte. */
static unsigned plan_pass(uint8_t kind, unsigned max_tiles) {
    int enc = state.current.encoding;
    unsigned count = 0, max_width = enc == ENCODING_TIGHT ? RUN_TILES_MAX : UINT8_MAX;
    unsigned max_height = kind == PHOTO ? JPEG_MAX_ROWS : UINT8_MAX;
    /* ZRLE budgets whole 64-pixel tiles, including the last partial ones. */
    unsigned ztiles = 0;
    if (enc == ENCODING_ZRLE) {
        ztiles = DEFLATE_PIECE_MAX / (1 + ZRLE_TILE * ZRLE_TILE * state.format.cbytes);
        if (ztiles * ZRLE_SPAN < max_width) max_width = ztiles * ZRLE_SPAN;
    }
    if (max_width > max_tiles) max_width = max_tiles;
    for (unsigned r = 0; r < state.rows; ++r)
        for (unsigned c = 0; c < state.columns; ++c) {
            uint8_t flags = state.sending[r * state.columns + c];
            if (!flags || (flags & PLANNED) || (kind && !(flags & kind))) continue;
            uint32_t colour = kind == SOLID ? *desktop_row(c * TILE, r * TILE) & 0xffffffu : 0;
            unsigned w = 1, h = 1;
            /* Hextile's grid starts at the rectangle origin. Keep a
             * clipped left or top edge in a separate strip. */
            if (enc != ENCODING_HEXTILE || c * TILE >= state.area.x)
                while (c + w < state.columns && w < max_width &&
                       tile_matches(c + w, r, kind, colour))
                    ++w;
            unsigned rows = max_height;
            if (enc == ENCODING_ZRLE) {
                unsigned zcols = (w + ZRLE_SPAN - 1) / ZRLE_SPAN;
                unsigned allowed = ztiles / zcols * ZRLE_SPAN;
                if (allowed < rows) rows = allowed;
            } else if (enc == ENCODING_HEXTILE && r * TILE < state.area.y) rows = 1;
            while (r + h < state.rows && h < rows && w * (h + 1) <= max_tiles) {
                unsigned dx = 0;
                while (dx < w && tile_matches(c + dx, r + h, kind, colour)) ++dx;
                if (dx < w) break;
                ++h;
            }
            if (kind == PHOTO && w * h < PHOTO_MIN_TILES) {
                for (unsigned dy = 0; dy < h; ++dy)
                    for (unsigned dx = 0; dx < w; ++dx)
                        state.sending[(r + dy) * state.columns + c + dx] &= (uint8_t)~PHOTO;
                continue;
            }
            if (kind == SOLID && w * h < SOLID_MIN_TILES) continue;
            claim_box(c, r, w, h, kind == PHOTO ? USE_JPEG : 0);
            ++count;
        }
    return count;
}

/* Without LastRect the rectangle count goes out before encoding, so
 * even a Tight fill that changes under us must fit as raw pixels. */
static unsigned plan(void) {
    memset(state.boxes, 0, state.tiles * sizeof(state.boxes[0]));
    if (state.current.encoding == ENCODING_RAW)
        return plan_pass(0, RAW_RECT_BYTES / (TILE * TILE * state.format.bytes));
    if (state.current.encoding != ENCODING_TIGHT) return plan_pass(0, UINT32_MAX);

    unsigned bytes = state.format.tpixel ? 3 : state.format.bytes;
    unsigned raw = DEFLATE_PIECE_MAX / (TILE * TILE * bytes);
    unsigned count = 0;
    if (state.jpeg) {
        bridge_photos();
        count += plan_pass(PHOTO, state.current.lastrect ? JPEG_MAX_TILES : raw);
    }
    count += plan_pass(SOLID, state.current.lastrect ? UINT32_MAX : raw);
    count += plan_pass(0, state.current.lastrect ? DEFLATE_PIECE_MAX / (TILE * TILE) : raw);
    return count;
}

static void shadow_take(unsigned x, unsigned y, unsigned width, unsigned height) {
    for (unsigned row = 0; row < height; ++row)
        memcpy(shadow_row(x, y + row), desktop_row(x, y + row), (size_t)width * 4);
}

/* Tight's lengths: 7 bits a byte, low first, the top bit saying more come;
 * COMPACT_MAX bytes at most. */
static uint8_t *put_compact(uint8_t *out, size_t length) {
    for (unsigned i = 0; i < COMPACT_MAX - 1 && length > 0x7f; ++i, length >>= 7)
        *out++ = (uint8_t)(length | 0x80);
    *out++ = (uint8_t)length;
    return out;
}

/* Data written at out + COMPACT_MAX, length bytes, after its length. */
static uint8_t *put_sized(uint8_t *out, size_t length) {
    uint8_t *after = put_compact(out, length);
    memmove(after, out + COMPACT_MAX, length);
    return after + length;
}

static uint8_t *put_tight_pixel(uint8_t *out, uint32_t rgb) {
    if (!state.format.tpixel) return put_pixel(out, rgb);
    *out++ = (uint8_t)(rgb >> 16);
    *out++ = (uint8_t)(rgb >> 8);
    *out++ = (uint8_t)rgb;
    return out;
}

/* The rectangle's colours into palette (up to limit) and each pixel's index
 * into them at indices; limit + 1 when it has more. */
static unsigned palette_of(struct tile r, unsigned limit, uint32_t *palette, uint8_t *indices) {
    memset(state.slots, 0, sizeof(state.slots));
    unsigned count = 0, index = 0, mask = (1u << SLOT_BITS) - 1;
    uint32_t previous = UINT32_MAX;
    for (unsigned row = 0; row < r.height; ++row) {
        const uint32_t *pixels = desktop_row(r.x, r.y + row);
        for (unsigned x = 0; x < r.width; ++x) {
            uint32_t colour = pixels[x] & 0xffffffu;
            if (colour != previous) {
                unsigned slot = colour * 0x9e3779b1u >> (32 - SLOT_BITS);
                while (state.slots[slot] && palette[state.slots[slot] - 1] != colour)
                    slot = (slot + 1) & mask;
                if (!state.slots[slot]) {
                    if (count == limit) return limit + 1;
                    palette[count++] = colour;
                    state.slots[slot] = (uint16_t)count;
                }
                previous = colour;
                index = state.slots[slot] - 1;
            }
            *indices++ = (uint8_t)index;
        }
    }
    return count;
}

/* Two colours' indices as bits, eight to a byte from the top, each row
 * whole bytes, over the indices. Returns their bytes. */
static size_t pack_bits(uint8_t *data, unsigned width, unsigned height) {
    const uint8_t *in = data;
    uint8_t *out = data;
    for (unsigned row = 0; row < height; ++row, in += width)
        for (unsigned x = 0; x < width; x += 8) {
            unsigned byte = 0;
            for (unsigned bit = 0; bit < 8; ++bit)
                byte = byte << 1 | (x + bit < width && in[x + bit]);
            *out++ = (uint8_t)byte;
        }
    return (size_t)(out - data);
}

/* Tight's data after its control, filter and palette: under TIGHT_DEFLATED
 * bytes as they are, else their length and the zlib stream's next piece,
 * which they were written at. */
static uint8_t *put_tight_data(uint8_t *out, uint8_t *ctrl, const uint8_t *data, size_t length) {
    if (length < TIGHT_DEFLATED) {
        memcpy(out, data, length);
        return out + length;
    }
    if (state.tight_reset) {
        *ctrl |= 0x01; /* reset stream 0 after a ZRLE interval */
        state.tight_reset = false;
    }
    return put_sized(out, deflate_piece(&state.deflate, length, out + COMPACT_MAX));
}

/* Encode one Tight rectangle r. Returns false only if r exceeded
 * DEFLATE_PIECE_MAX as raw/JPEG and must be split into 16px strips (only
 * possible when LastRect is active). */
static bool send_tight_rect(struct tile r, bool try_jpeg, bool check_solid) {
    uint8_t *base = state.send + state.send_length;
    uint8_t *out = put_rect(base, r.x, r.y, r.width, r.height, ENCODING_TIGHT);
    uint32_t colour;
    if (check_solid && rect_is_solid(r, &colour)) {
        *out++ = TIGHT_FILL;
        out = put_tight_pixel(out, colour);
        shadow_take(r.x, r.y, r.width, r.height);
        state.send_length = (unsigned)(out - state.send);
        return true;
    }
    if (try_jpeg) {
        uint8_t *jpeg = out + 1 + COMPACT_MAX;
        size_t length = jpeg_encode(&state.jpeg_quality, desktop_row(r.x, r.y), state.width,
                                    r.width, r.height, jpeg,
                                    (size_t)(state.send + SEND_BYTES - jpeg));
        if (length) {
            *out = TIGHT_JPEG;
            out = put_sized(out + 1, length);
            shadow_take(r.x, r.y, r.width, r.height);
            state.send_length = (unsigned)(out - state.send);
            return true;
        }
        /* Extreme noise exceeded room: fall through or split. */
    }
    size_t pixels_count = (size_t)r.width * r.height;
    unsigned px_bytes = state.format.tpixel ? 3 : state.format.bytes;
    if (pixels_count > DEFLATE_PIECE_MAX) return false;
    uint8_t *data = deflate_input(&state.deflate, pixels_count * px_bytes <= DEFLATE_PIECE_MAX
                                                      ? pixels_count * px_bytes
                                                      : DEFLATE_PIECE_MAX);
    uint32_t palette[256];
    unsigned colours = palette_of(r, 256, palette, data);
    if (colours == 1) {
        *out++ = TIGHT_FILL;
        out = put_tight_pixel(out, palette[0]);
    } else if (colours <= 256) {
        uint8_t *ctrl = out;
        *out++ = TIGHT_FILTER;
        *out++ = TIGHT_PALETTE;
        *out++ = (uint8_t)(colours - 1);
        for (unsigned i = 0; i < colours; ++i) out = put_tight_pixel(out, palette[i]);
        size_t length = colours == 2 ? pack_bits(data, r.width, r.height) : pixels_count;
        out = put_tight_data(out, ctrl, data, length);
    } else {
        if (pixels_count * px_bytes > DEFLATE_PIECE_MAX) return false;
        uint8_t *ctrl = out;
        *out++ = 0; /* stream 0, the pixels as they are */
        uint8_t *pixel = data;
        if (state.format.tpixel) {
            for (unsigned row = 0; row < r.height; ++row) {
                const uint32_t *pixels = desktop_row(r.x, r.y + row);
                for (unsigned x = 0; x < r.width; ++x) {
                    uint32_t rgb = pixels[x];
                    pixel[0] = (uint8_t)(rgb >> 16);
                    pixel[1] = (uint8_t)(rgb >> 8);
                    pixel[2] = (uint8_t)rgb;
                    pixel += 3;
                }
            }
        } else {
            for (unsigned row = 0; row < r.height; ++row) {
                const uint32_t *pixels = desktop_row(r.x, r.y + row);
                for (unsigned x = 0; x < r.width; ++x) pixel = put_pixel(pixel, pixels[x]);
            }
        }
        out = put_tight_data(out, ctrl, data, (size_t)(pixel - data));
    }
    shadow_take(r.x, r.y, r.width, r.height);
    state.send_length = (unsigned)(out - state.send);
    return true;
}

/* Encode one <= 64x64 ZRLE sub-tile (RFC 6143 7.7.6) into out, using scratch
 * (4096 bytes) for palette indices. Always emits at most 1 + w * h * cbytes. */
static uint8_t *zrle_tile(uint8_t *out, struct tile t, uint8_t *scratch) {
    unsigned cbytes = state.format.cbytes, total = t.width * t.height;
    unsigned raw_bytes = 1 + total * cbytes;
    uint32_t palette[127];
    unsigned colours = palette_of(t, 127, palette, scratch);
    if (colours == 1) {
        *out++ = 1; /* solid */
        return put_cpixel(out, palette[0]);
    }
    if (colours <= 16) {
        unsigned bits = colours == 2 ? 1 : colours <= 4 ? 2 : 4;
        unsigned per_byte = 8 / bits;
        unsigned row_bytes = (t.width + per_byte - 1) / per_byte;
        unsigned packed_bytes = 1 + colours * cbytes + t.height * row_bytes;
        if (packed_bytes <= raw_bytes) {
            *out++ = (uint8_t)colours;
            for (unsigned i = 0; i < colours; ++i) out = put_cpixel(out, palette[i]);
            const uint8_t *in = scratch;
            for (unsigned row = 0; row < t.height; ++row, in += t.width) {
                for (unsigned x = 0; x < t.width; x += per_byte) {
                    unsigned byte = 0;
                    for (unsigned k = 0; k < per_byte; ++k)
                        byte = (byte << bits) | (x + k < t.width ? in[x + k] : 0);
                    *out++ = (uint8_t)byte;
                }
            }
            return out;
        }
    }
    if (colours <= 127) {
        uint8_t *p = out, *limit = out + raw_bytes;
        if (1 + colours * cbytes < raw_bytes) {
            *p++ = (uint8_t)(128 + colours);
            for (unsigned i = 0; i < colours; ++i) p = put_cpixel(p, palette[i]);
            for (unsigned i = 0; i < total;) {
                uint8_t idx = scratch[i];
                unsigned run = 1;
                while (i + run < total && scratch[i + run] == idx) ++run;
                i += run;
                if (run == 1) {
                    if (p >= limit) goto raw_zrle;
                    *p++ = idx;
                } else {
                    unsigned rem = run - 1, extra = rem / 255 + 1;
                    if (p + 1 + extra > limit) goto raw_zrle;
                    *p++ = (uint8_t)(idx | 0x80);
                    while (rem >= 255) {
                        *p++ = 255;
                        rem -= 255;
                    }
                    *p++ = (uint8_t)rem;
                }
            }
            return p;
        }
    }
raw_zrle:
    *out++ = 0; /* raw */
    if (state.format.native) {
        for (unsigned row = 0; row < t.height; ++row) {
            const uint32_t *pixels = desktop_row(t.x, t.y + row);
            for (unsigned x = 0; x < t.width; ++x) {
                uint32_t rgb = pixels[x];
                out[0] = (uint8_t)rgb;
                out[1] = (uint8_t)(rgb >> 8);
                out[2] = (uint8_t)(rgb >> 16);
                out += 3;
            }
        }
    } else {
        for (unsigned row = 0; row < t.height; ++row) {
            const uint32_t *pixels = desktop_row(t.x, t.y + row);
            for (unsigned x = 0; x < t.width; ++x) out = put_cpixel(out, pixels[x]);
        }
    }
    return out;
}

static void send_zrle(struct tile r) {
    uint8_t *out =
        put_rect(state.send + state.send_length, r.x, r.y, r.width, r.height, ENCODING_ZRLE);
    unsigned zcols = (r.width + ZRLE_TILE - 1) / ZRLE_TILE;
    unsigned zrows = (r.height + ZRLE_TILE - 1) / ZRLE_TILE;
    size_t worst = (size_t)zcols * zrows * (1 + ZRLE_TILE * ZRLE_TILE * state.format.cbytes);
    uint8_t *data = deflate_input(&state.deflate, worst), *p = data;
    /* out + 4 has > 128 KiB free until deflate_piece writes there: reuse 4 KiB as scratch. */
    uint8_t *scratch = out + 4;
    for (unsigned ty = 0; ty < r.height; ty += ZRLE_TILE) {
        unsigned th = r.height - ty < ZRLE_TILE ? r.height - ty : ZRLE_TILE;
        for (unsigned tx = 0; tx < r.width; tx += ZRLE_TILE) {
            unsigned tw = r.width - tx < ZRLE_TILE ? r.width - tx : ZRLE_TILE;
            p = zrle_tile(p, (struct tile){r.x + tx, r.y + ty, tw, th}, scratch);
        }
    }
    size_t packed = deflate_piece(&state.deflate, (size_t)(p - data), out + 4);
    out = put32(out, (uint32_t)packed) + packed;
    shadow_take(r.x, r.y, r.width, r.height);
    state.send_length = (unsigned)(out - state.send);
}

static void send_raw(struct tile r) {
    uint8_t *out =
        put_rect(state.send + state.send_length, r.x, r.y, r.width, r.height, ENCODING_RAW);
    for (unsigned row = 0; row < r.height; ++row) {
        const uint32_t *pixels = desktop_row(r.x, r.y + row);
        if (state.format.native) {
            memcpy(out, pixels, (size_t)r.width * 4);
            out += (size_t)r.width * 4;
        } else {
            for (unsigned x = 0; x < r.width; ++x) out = put_pixel(out, pixels[x]);
        }
    }
    shadow_take(r.x, r.y, r.width, r.height);
    state.send_length = (unsigned)(out - state.send);
}

static bool copy_row_same(const struct copy *c, unsigned row) {
    const uint32_t *d = desktop_row(c->to.x, c->to.y + row);
    const uint32_t *sh = shadow_row(c->to.x, c->to.y + row);
    for (unsigned x = 0; x < c->to.width; ++x)
        if ((d[x] ^ sh[x]) & 0xffffffu) return false;
    return true;
}

static int copy_row_score(const struct copy *c, unsigned row) {
    const uint32_t *d = desktop_row(c->to.x, c->to.y + row);
    const uint32_t *sh = shadow_row(c->to.x, c->to.y + row);
    const uint32_t *src = shadow_row(c->from.x, c->from.y + row);
    int score = 0;
    for (unsigned x = 0; x < c->to.width; ++x) {
        uint32_t pixel = d[x];
        if ((pixel ^ src[x]) & 0xffffffu) score -= 2;
        else if ((pixel ^ sh[x]) & 0xffffffu) ++score;
    }
    return score;
}

static void copy_strip_scores(const struct copy *c, unsigned base, unsigned strip,
                              int scores[TILE]) {
    memset(scores, 0, strip * sizeof(*scores));
    for (unsigned row = 0; row < c->to.height; ++row) {
        const uint32_t *d = desktop_row(c->to.x + base, c->to.y + row);
        const uint32_t *sh = shadow_row(c->to.x + base, c->to.y + row);
        const uint32_t *src = shadow_row(c->from.x + base, c->from.y + row);
        for (unsigned x = 0; x < strip; ++x) {
            uint32_t pixel = d[x];
            if ((pixel ^ src[x]) & 0xffffffu) scores[x] -= 2;
            else if ((pixel ^ sh[x]) & 0xffffffu) ++scores[x];
        }
    }
}

/* Shrink a scroll's CopyRect away from stationary edges (such as a browser
 * side bar, fixed header/footer, or scrollbar) that already match the shadow
 * or that shifting would corrupt instead of matching the desktop. False when
 * nothing remains worth copying. */
static bool trim_copy(struct copy *c, bool exact) {
    while (c->to.height && copy_row_same(c, 0)) {
        ++c->from.y;
        ++c->to.y;
        --c->from.height;
        --c->to.height;
    }
    if (!c->to.height) return false;
    while (c->to.height && copy_row_same(c, c->to.height - 1)) {
        --c->from.height;
        --c->to.height;
    }
    unsigned left = c->to.width, right = 0;
    for (unsigned row = 0; row < c->to.height; ++row) {
        const uint32_t *d = desktop_row(c->to.x, c->to.y + row);
        const uint32_t *sh = shadow_row(c->to.x, c->to.y + row);
        for (unsigned x = 0; x < left; ++x)
            if ((d[x] ^ sh[x]) & 0xffffffu) {
                left = x;
                break;
            }
        for (unsigned x = c->to.width; x > right; --x)
            if ((d[x - 1] ^ sh[x - 1]) & 0xffffffu) {
                right = x;
                break;
            }
        if (!left && right == c->to.width) break;
    }
    if (left >= right) return false;
    c->from.x += left;
    c->to.x += left;
    c->from.width = c->to.width = right - left;
    if (!exact) return true;

    /* Drop the worst non-positive prefix on each edge, looking past up to
     * PROBE rows/columns of solid padding before a fixed header or edge UI. */
    enum { PROBE = 32 };
    {
        int64_t sum = 0, best = 0;
        unsigned drop = 0, clean = 0;
        for (unsigned r = 0; r < c->to.height; ++r) {
            sum += copy_row_score(c, r);
            if (sum <= best) {
                best = sum;
                drop = r + 1;
                clean = 0;
            } else if (++clean == PROBE) break;
        }
        c->from.y += drop;
        c->to.y += drop;
        c->from.height -= drop;
        c->to.height -= drop;
    }
    if (!c->to.height) return false;
    {
        int64_t sum = 0, best = 0;
        unsigned drop = 0, clean = 0;
        for (unsigned r = 0; r < c->to.height; ++r) {
            sum += copy_row_score(c, c->to.height - 1 - r);
            if (sum <= best) {
                best = sum;
                drop = r + 1;
                clean = 0;
            } else if (++clean == PROBE) break;
        }
        c->from.height -= drop;
        c->to.height -= drop;
    }
    if (!c->to.height) return false;
    {
        int64_t sum = 0, best = 0;
        unsigned drop = 0, clean = 0;
        for (unsigned off = 0; off < c->to.width && clean < PROBE; off += TILE) {
            unsigned strip = c->to.width - off < TILE ? c->to.width - off : TILE;
            int scores[TILE];
            copy_strip_scores(c, off, strip, scores);
            for (unsigned x = 0; x < strip; ++x) {
                sum += scores[x];
                if (sum <= best) {
                    best = sum;
                    drop = off + x + 1;
                    clean = 0;
                } else if (++clean == PROBE) break;
            }
        }
        c->from.x += drop;
        c->to.x += drop;
        c->from.width -= drop;
        c->to.width -= drop;
    }
    if (!c->to.width) return false;
    {
        int64_t sum = 0, best = 0;
        unsigned drop = 0, clean = 0;
        for (unsigned off = 0; off < c->to.width && clean < PROBE; off += TILE) {
            unsigned strip = c->to.width - off < TILE ? c->to.width - off : TILE;
            unsigned base = c->to.width - off - strip;
            int scores[TILE];
            copy_strip_scores(c, base, strip, scores);
            for (unsigned x = 0; x < strip; ++x) {
                sum += scores[strip - 1 - x];
                if (sum <= best) {
                    best = sum;
                    drop = off + x + 1;
                    clean = 0;
                } else if (++clean == PROBE) break;
            }
        }
        c->from.width -= drop;
        c->to.width -= drop;
    }
    return c->to.width != 0;
}

/* An update starts: the viewer's latest format and encodings, then the
 * queued scrolls, moved in the shadow as the viewer will move them. None
 * while a tile is forced: the viewer may hold nothing to move there. */
static void update_begin(void) {
    if (state.format_wanted) {
        state.format = state.wanted_format;
        state.format_wanted = false;
    }
    state.current = state.wanted;
    state.refreshing = state.refresh.width != 0;
    state.area = state.refreshing ? state.refresh : state.region;
    if (state.refreshing) {
        state.refresh.width = 0;
        state.more_messages |= state.viewer->count != 0;
    }
    /* A scroll can cross the subscription boundary. Compare the visible
     * pixels in that case instead of moving pixels outside the viewer's area. */
    if (state.refreshing || !whole_screen(state.area)) state.current.copyrect = false;
    state.jpeg = state.current.encoding == ENCODING_TIGHT && state.current.quality >= 0 &&
                 state.format.tpixel;
    if (state.jpeg) jpeg_quality_set(&state.jpeg_quality, jpeg_qualities[state.current.quality]);
    if (state.current.encoding == ENCODING_TIGHT || state.current.encoding == ENCODING_ZRLE) {
        if (state.deflate_owner && state.deflate_owner != state.current.encoding) {
            /* Each piece ends on a byte boundary. Discard the match history
             * when reusing the buffer, but resume ZRLE without a new header. */
            if (state.deflate_owner == ENCODING_ZRLE) state.zrle_started = state.deflate.started;
            deflate_init(&state.deflate, state.deflate.buffer);
            if (state.current.encoding == ENCODING_TIGHT) state.tight_reset = true;
            else state.deflate.started = state.zrle_started;
        }
        state.deflate_owner = state.current.encoding;
    }
    /* Moves the shadow has had and the viewer no longer takes: all of the
     * screen, then. */
    if (!state.current.copyrect && state.copy_count) {
        state.copy_count = 0;
        mark(0, 0, state.width, state.height, FORCED);
    }
    bool forced = !state.current.copyrect;
    for (unsigned i = 0; i < state.tiles && !forced; ++i) forced = state.dirty[i] == FORCED;
    for (unsigned i = 0; i < state.scroll_count && !forced; ++i) {
        const struct user_surface_scroll *s = &state.scrolls[i];
        struct copy c;
        pixel_scroll_boxes(s, &c.from, &c.to);
        if (!trim_copy(&c, i + 1 == state.scroll_count)) continue;
        state.copies[state.copy_count++] = c;
        for (unsigned n = 0; n < c.to.height; ++n) {
            unsigned row = s->dy > 0 ? c.to.height - 1 - n : n;
            memmove(shadow_row(c.to.x, c.to.y + row), shadow_row(c.from.x, c.from.y + row),
                    (size_t)c.to.width * 4);
        }
    }
    state.scroll_count = 0;
    /* A one-off refresh can leave changes in the subscribed area to send. */
    state.damaged = state.refreshing;
    state.at = state.sub_x = state.sub_y = 0;
    state.stage = SCAN;
}

/* A step of the update: emits queued control messages at IDLE, scans
 * STEP_TILES tiles, or encodes the next rectangle (or Hextile batch). False
 * when nothing can proceed until the viewer asks, the desktop changes or the
 * send buffer drains. */
static bool update_step(void) {
    if (state.stage == IDLE) {
        if (state.fence == WAIT_NEXT || state.fence == FLUSH_FENCE) return false;
        if (state.fence == SEND_FENCE) {
            if (!room()) return false;
            uint8_t *out = state.send + state.send_length;
            *out++ = 248; /* ServerFence */
            *out++ = 0;
            *out++ = 0;
            *out++ = 0;
            out = put32(out, state.fence_flags);
            *out++ = state.fence_len;
            if (state.fence_len) {
                memcpy(out, state.fence_payload, state.fence_len);
                out += state.fence_len;
            }
            state.send_length = (unsigned)(out - state.send);
            if (state.fence_flags & FENCE_BLOCK_AFTER) state.fence = FLUSH_FENCE;
            else {
                state.fence = NO_FENCE;
                state.more_messages |= state.viewer->count != 0;
            }
            return true;
        }
        if (state.send_eocu) {
            if (!room()) return false;
            state.send[state.send_length++] = 150; /* EndOfContinuousUpdates */
            state.send_eocu = false;
            state.more_messages |= state.viewer->count != 0;
            return true;
        }
        if (!(state.requested || state.continuous) || !state.damaged) return false;
        update_begin();
    }
    if (state.stage == SCAN) {
        bool classify = state.current.encoding == ENCODING_TIGHT;
        unsigned col = state.at % state.columns, row = state.at / state.columns;
        for (unsigned compared = 0; state.at < state.tiles && compared < STEP_TILES; ++state.at) {
            uint8_t level = state.refreshing ? FORCED : state.dirty[state.at];
            struct tile t = level ? tile_box(col, row, 1, 1) : (struct tile){0};
            if (t.width) {
                /* A one-off refresh must not consume damage on the other
                 * side of its boundary in the same tile. */
                if (!state.refreshing || (t.width == TILE && t.height == TILE) ||
                    whole_screen(state.area))
                    state.dirty[state.at] = CLEAN;
                if (classify) {
                    ++compared;
                    if (level == FORCED || rect_differs(t))
                        state.sending[state.at] = classify_tile(t, level, state.jpeg);
                } else if (level == FORCED) {
                    state.sending[state.at] = FORCED;
                } else {
                    ++compared;
                    if (rect_differs(t)) state.sending[state.at] = DIRTY;
                }
            }
            if (++col == state.columns) {
                col = 0;
                ++row;
            }
        }
        if (state.at < state.tiles) return true;
        if (!room()) return false;
        unsigned rectangles = state.copy_count + plan();
        if (!rectangles) { /* nothing differed: the request waits on */
            state.stage = IDLE;
            state.requested_again = false;
            return true;
        }
        uint8_t *out = state.send + state.send_length;
        *out++ = 0; /* FramebufferUpdate */
        *out++ = 0;
        out = put16(out, state.current.lastrect ? 0xffffu : rectangles);
        for (unsigned i = 0; i < state.copy_count; ++i) {
            const struct copy *c = &state.copies[i];
            out = put_rect(out, c->to.x, c->to.y, c->to.width, c->to.height, ENCODING_COPYRECT);
            out = put16(put16(out, c->from.x), c->from.y);
        }
        state.copy_count = 0;
        state.send_length = (unsigned)(out - state.send);
        state.stage = SEND;
        state.at = state.sub_x = state.sub_y = 0;
        return true;
    }
    while (state.at < state.tiles && !state.boxes[state.at].width) ++state.at;
    if (state.at == state.tiles) {
        if (state.current.lastrect) {
            if (!room()) return false;
            uint8_t *out = put_rect(state.send + state.send_length, 0, 0, 0, 0,
                                    (uint32_t)ENCODING_LASTRECT);
            state.send_length = (unsigned)(out - state.send);
        }
        state.stage = IDLE;
        state.requested = state.requested_again;
        state.requested_again = false;
        return true;
    }
    unsigned c0 = state.at % state.columns, r0 = state.at / state.columns;
    unsigned w = state.boxes[state.at].width, h = state.boxes[state.at].height;
    int enc = state.current.encoding;

    if (enc != ENCODING_HEXTILE) {
        if (!room()) return false;
        struct tile box = tile_box(c0, r0, w, h);
        if (enc == ENCODING_ZRLE) send_zrle(box);
        else if (enc == ENCODING_RAW) send_raw(box);
        else {
            uint8_t flags = state.sending[state.at];
            if (state.sub_y || !send_tight_rect(box, flags & USE_JPEG, flags & SOLID)) {
                /* With LastRect an oversized block can go one strip at a time. */
                (void)send_tight_rect(tile_box(c0, r0 + state.sub_y, w, 1), false, false);
                clear_box(c0, r0 + state.sub_y, w, 1);
                if (++state.sub_y == h) {
                    state.sub_y = 0;
                    ++state.at;
                }
                return true;
            }
        }
        clear_box(c0, r0, w, h);
        ++state.at;
        return true;
    }

    /* ENCODING_HEXTILE: stream tiles of the 2D rectangle up to STEP_TILES per step. */
    unsigned sent = 0;
    while (sent < STEP_TILES) {
        if (!room()) return sent != 0;
        uint8_t *out = state.send + state.send_length;
        if (!state.sub_x && !state.sub_y) {
            struct tile r = tile_box(c0, r0, w, h);
            out = put_rect(out, r.x, r.y, r.width, r.height, ENCODING_HEXTILE);
        }
        struct tile t = tile_box(c0 + state.sub_x, r0 + state.sub_y, 1, 1);
        out = hextile(out, t);
        shadow_take(t.x, t.y, t.width, t.height);
        state.send_length = (unsigned)(out - state.send);
        state.sending[(r0 + state.sub_y) * state.columns + c0 + state.sub_x] = CLEAN;
        ++sent;
        if (++state.sub_x == w) {
            state.sub_x = 0;
            if (++state.sub_y == h) {
                state.sub_y = 0;
                ++state.at;
                break;
            }
        }
    }
    return true;
}

bool remote_desktop_connected(void) { return state.viewer != 0; }

bool remote_desktop_busy(void) {
    if (!state.viewer || state.viewer->failed) return false;
    if (state.more_messages) return true;
    if (state.stage == IDLE) {
        if (state.fence == WAIT_NEXT || state.fence == FLUSH_FENCE) return false;
        if (state.send_eocu || state.fence == SEND_FENCE) return room();
        return (state.requested || state.continuous) && state.damaged;
    }
    return (state.stage == SCAN && state.at < state.tiles) || room();
}

bool remote_desktop_waiting(void) {
    if (!state.viewer || state.viewer->failed || !state.viewer->pcb) return false;
    return state.stage != IDLE || state.send_sent < state.send_length ||
           tcp_sndqueuelen(state.viewer->pcb) != 0;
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

/* A keysym's key, as virtio-input numbers keys (user_abi.h); shift: 1 or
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
        default: return 0;
    }
}

static unsigned modifiers(void) {
    const bool *held = state.held;
    return (held[42] || held[54] ? USER_KEY_SHIFT : 0) |
           (held[29] || held[97] ? USER_KEY_CTRL : 0) | (held[56] || held[100] ? USER_KEY_ALT : 0) |
           (held[125] || held[126] ? USER_KEY_META : 0);
}

static void key(unsigned code, bool down, int shift) {
    bool was = state.held[code], modifier = code == 42 || code == 54 || code == 29 || code == 97 ||
                                            code == 56 || code == 100 || code == 125 || code == 126;
    /* A release without its press, or a held modifier repeating. */
    if (!code || (!down && !was) || (down && was && modifier)) return;
    state.held[code] = down;
    unsigned held = modifiers();
    if (shift >= 0) held = (held & ~(unsigned)USER_KEY_SHIFT) | (shift ? USER_KEY_SHIFT : 0);
    page_host_remote_key(&(struct user_event){.type = USER_EVENT_KEY,
                                              .flags = (down ? USER_EVENT_DOWN : 0) |
                                                       (down && was ? USER_EVENT_REPEAT : 0),
                                              .modifiers = held,
                                              .code = code});
}

static void pointer(unsigned buttons, unsigned x, unsigned y) {
    /* The viewer's pixel in the desktop's coordinates. */
    const struct framebuffer *d = state.desktop;
    if (x >= state.width) x = state.width - 1;
    if (y >= state.height) y = state.height - 1;
    struct pointer_event event = {(uint32_t)((uint64_t)x * gfx_columns(d) / state.width),
                                  (uint32_t)((uint64_t)y * gfx_rows(d) / state.height),
                                  buttons & 1, false};
    /* Buttons 4 and 5 are the wheel's steps, up and down. */
    unsigned pressed = buttons & ~(unsigned)state.buttons;
    state.buttons = (uint8_t)buttons;
    page_host_remote_pointer(&event, pressed & 8 ? 1 : pressed & 16 ? -1 : 0);
}

/* Connections. */

/* A viewer's buffers: the copy of what it has, what it sent, what goes to
 * it, and the zlib stream's memory. */
static void buffers_free(void) {
    if (state.shadow) vm_cpu_free(state.shadow, shadow_pages());
    if (state.received) vm_cpu_free(state.received, VIEWER_PAGES);
    if (state.send) vm_cpu_free(state.send, SEND_PAGES);
    if (state.deflate.buffer) vm_cpu_free(state.deflate.buffer, DEFLATE_PAGES);
    state.shadow = 0;
    state.received = state.send = state.deflate.buffer = 0;
}

static void viewer_end(void) {
    for (unsigned code = 1; code < 256; ++code) key(code, false, -1);
    if (state.buttons & 1) page_host_remote_pointer(&(struct pointer_event){.cancelled = true}, 0);
    state.buttons = 0;
    buffers_free();
    state.viewer->ring = state.viewer->handshake;
    state.viewer->size = HANDSHAKE_BYTES;
    state.viewer->head = state.viewer->count = 0;
    state.viewer = 0;
    ip4_addr_set_zero(&state.peer);
}

static void drop(struct client *c) {
    if (c == state.viewer) viewer_end();
    if (c->pcb) network_close(c->pcb);
    c->pcb = 0;
    c->phase = FREE;
}

/* The client's handshake is done: it is the viewer, in place of the last. */
static void viewer_begin(struct client *c) {
    if (state.viewer) drop(state.viewer);
    state.shadow = vm_cpu_alloc(shadow_pages());
    state.received = vm_cpu_alloc(VIEWER_PAGES);
    state.send = vm_cpu_alloc(SEND_PAGES);
    state.deflate.buffer = vm_cpu_alloc(DEFLATE_PAGES);
    if (!state.shadow || !state.received || !state.send || !state.deflate.buffer) {
        buffers_free();
        c->failed = true;
        return;
    }
    deflate_init(&state.deflate, state.deflate.buffer);
    state.deflate_owner = 0;
    state.zrle_started = state.tight_reset = false;
    /* RFC 6928 IW10: lwIP starts at 3 MSS (4380 B), adding two extra RTTs to
     * the first frame on remote links. */
    if (c->pcb && c->pcb->cwnd < (tcpwnd_size_t)(10u * c->pcb->mss))
        c->pcb->cwnd = (tcpwnd_size_t)(10u * c->pcb->mss);
    /* What came behind the handshake moves to the viewer's ring. */
    for (unsigned i = 0; i < c->count; ++i)
        state.received[i] = c->handshake[(c->head + i) % HANDSHAKE_BYTES];
    c->ring = state.received;
    c->size = VIEWER_BYTES;
    c->head = 0;
    state.viewer = c;
    ip4_addr_copy(state.peer, *ip_2_ip4(&c->pcb->remote_ip));
    (void)format_set(&state.format, native_format);
    state.format_wanted = false;
    state.wanted = (struct encodings){.encoding = ENCODING_RAW, .quality = -1};
    state.requested = state.requested_again = false;
    state.continuous = state.continuous_announced = state.send_eocu = false;
    state.region = screen();
    state.refresh.width = 0;
    state.fence_announced = state.more_messages = false;
    state.fence = NO_FENCE;
    state.stage = IDLE;
    state.at = state.sub_x = state.sub_y = 0;
    state.scroll_count = state.copy_count = state.send_length = state.send_sent = 0;
    memset(state.sending, CLEAN, sizeof(state.sending));
    memset(state.held, 0, sizeof(state.held));
    state.buttons = 0;
    mark(0, 0, state.width, state.height, FORCED);
    /* A scaled page reaches the desktop's picture only while a viewer
     * watches (kernel/protection/page_host.c, compose_scaled). */
    page_host_redraw();
    uint8_t init[24 + 4], *out = put16(put16(init, state.width), state.height);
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

/* A SetEncodings message read whole: raw when it named no compressed encoding. */
static void encodings_take(void) {
    state.wanted = state.reading;
    if (state.wanted.encoding < 0) state.wanted.encoding = ENCODING_RAW;
    if (state.wanted.fence && !state.fence_announced) {
        state.fence_announced = true;
        state.fence = SEND_FENCE;
        state.fence_flags = FENCE_REQUEST;
        state.fence_len = 0;
    }
    if (state.wanted.continuous && !state.continuous_announced) {
        state.continuous_announced = true;
        state.send_eocu = true;
    }
}

/* The client's next message, or handshake step, once all of it has come;
 * false when there is none to act on yet. */
static bool message(struct client *c) {
    static const uint8_t sizes[] = {20, 0, 4, 10, 8, 6, 8}; /* by message type */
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
            if (memcmp(b, "RFB 003.", 8) || b[11] != '\n' || b[8] < '0' || b[8] > '9' ||
                b[9] < '0' || b[9] > '9' || b[10] < '0' || b[10] > '9') {
                c->failed = true;
                return false;
            }
            c->minor = (b[8] - '0') * 100u + (b[9] - '0') * 10u + (b[10] - '0');
            /* Security type None (RFC 6143 7.1.2). 3.3 has the server name
             * it; 3.7 and 3.8 offer it, and only 3.8 sends SecurityResult. */
            if (c->minor < 7) {
                reply(c, (const uint8_t[]){0, 0, 0, 1}, 4);
                c->phase = CLIENT_INIT;
            } else {
                reply(c, (const uint8_t[]){1, 1}, 2);
                c->phase = SECURITY;
            }
            return true;
        case SECURITY:
            if (!take(c, b, 1)) return false;
            if (b[0] != 1) c->failed = true;
            else {
                if (c->minor >= 8) reply(c, (const uint8_t[]){0, 0, 0, 0}, 4);
                c->phase = CLIENT_INIT;
            }
            return true;
        case CLIENT_INIT:
            if (!take(c, b, 1)) return false;
            viewer_begin(c);
            return true;
        case ENCODINGS: {
            if (!take(c, b, 4)) return false;
            uint32_t encoding = get32(b), level = encoding - (uint32_t)ENCODING_QUALITY;
            if (encoding == ENCODING_COPYRECT) state.reading.copyrect = true;
            else if (encoding == (uint32_t)ENCODING_LASTRECT) state.reading.lastrect = true;
            else if (encoding == (uint32_t)ENCODING_FENCE) state.reading.fence = true;
            else if (encoding == (uint32_t)ENCODING_CONTINUOUS) state.reading.continuous = true;
            else if (level <= 9) state.reading.quality = (int)level;
            else if (state.reading.encoding < 0 &&
                     (encoding == ENCODING_TIGHT || encoding == ENCODING_ZRLE ||
                      encoding == ENCODING_HEXTILE))
                state.reading.encoding = (int)encoding;
            if (!--c->encodings) {
                encodings_take();
                c->phase = MESSAGE;
            }
            return true;
        }
        case MESSAGE: break;
        default: return false;
    }
    if (!c->count) return false;
    unsigned type = c->ring[c->head];
    if (type == 150) { /* EnableContinuousUpdates */
        if (!take(c, b, 10)) return false;
        /* Pixels outside a partial subscription may never have been sent,
         * including the unseen part of a tile on the subscription edge. */
        bool partial = state.continuous && !whole_screen(state.region);
        state.continuous = b[1] != 0;
        state.region = state.continuous ? request_area(b) : screen();
        if (state.stage == SCAN && !state.refreshing) scan_again();
        if (partial)
            mark(state.region.x, state.region.y, state.region.width, state.region.height, FORCED);
        if (state.continuous) {
            state.requested = state.requested_again = false;
            state.damaged = true;
        } else {
            state.send_eocu = true;
        }
        return true;
    }
    if (type == 248) { /* Fence */
        if (c->count < 9) return false;
        unsigned len = c->ring[(c->head + 8) % c->size];
        if (len > sizeof(state.fence_payload)) {
            c->failed = true;
            return false;
        }
        if (c->count < 9 + len) return false;
        if (state.fence == WAIT_NEXT) { /* SyncNext followed by another fence */
            state.fence = SEND_FENCE;
            return false;
        }
        (void)take(c, b, 9);
        if (len) (void)take(c, state.fence_payload, len);
        uint32_t flags = get32(b + 4);
        if (flags & FENCE_REQUEST) {
            state.fence_flags = flags & (FENCE_BLOCK_BEFORE | FENCE_BLOCK_AFTER | FENCE_SYNC_NEXT);
            state.fence_len = (uint8_t)len;
            state.fence = flags & FENCE_SYNC_NEXT ? WAIT_NEXT : SEND_FENCE;
        }
        return true;
    }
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
            state.reading = (struct encodings){.encoding = -1, .quality = -1};
            c->encodings = get16(b + 2);
            if (c->encodings) c->phase = ENCODINGS;
            else encodings_take();
            break;
        case 3: /* FramebufferUpdateRequest; not incremental: the region whole */
            if (state.continuous) {
                if (!b[1]) {
                    state.refresh = request_area(b);
                    if (state.refresh.width) state.damaged = true;
                }
                break;
            }
            if (!b[1]) {
                /* A move still to send may take pixels from that region, which
                 * the viewer no longer has: all of the screen, then. */
                if (state.copy_count) {
                    scan_again();
                    state.copy_count = 0;
                    mark(0, 0, state.width, state.height, FORCED);
                } else if (!mark_forced(request_area(b))) break;
            }
            if (state.stage == IDLE) state.requested = true;
            else state.requested_again = true;
            break;
        case 4: { /* KeyEvent */
            int shift;
            unsigned code = key_code(get32(b + 4), &shift);
            key(code, b[1] != 0, shift);
            break;
        }
        case 5: /* PointerEvent: drop pure motion immediately superseded in the ring */
            if (b[1] == state.buttons && !(b[1] & 24) && c->count >= 6 && c->ring[c->head] == 5 &&
                c->ring[(c->head + 1) % c->size] == b[1])
                break;
            pointer(b[1], get16(b + 2), get16(b + 4));
            break;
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
    /* The viewer's ring has room for all its window lets through. A
     * handshake's has for any handshake: lwIP keeps what does not fit and
     * offers it again, until the client is dropped for the time it took. */
    if (p->tot_len > c->size - c->count) return ERR_MEM;
    network_ring_put(c->ring, c->size, c->head, c->count, p);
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

/* Take a connection while a place is free. */
static err_t accepted(void *argument, struct tcp_pcb *pcb, err_t error) {
    (void)argument;
    if (error != ERR_OK || !pcb) return ERR_VAL;
    struct client *c = 0;
    for (unsigned i = 0; i < CLIENTS && !c; ++i)
        if (state.clients[i].phase == FREE) c = &state.clients[i];
    if (!state.on || !c) return ERR_MEM;
    network_configure_client(pcb);
    c->pcb = pcb;
    c->phase = VERSION;
    c->failed = false;
    c->deadline = state.now + HANDSHAKE_US;
    c->ring = c->handshake;
    c->size = HANDSHAKE_BYTES;
    c->head = c->count = c->skip = c->encodings = 0;
    tcp_arg(pcb, c);
    tcp_recv(pcb, received);
    tcp_err(pcb, lost);
    reply(c, "RFB 003.008\n", 12);
    return ERR_OK;
}

void remote_desktop_poll(uint64_t now, bool addressed) {
    if (!state.desktop) return;
    state.now = now;
    bool enabled = addressed && state.on;
    network_listen(&state.listener, enabled, REMOTE_DESKTOP_PORT, accepted, 0);
    state.more_messages = false;
    for (unsigned i = 0; i < CLIENTS; ++i) {
        struct client *c = &state.clients[i];
        if (c->phase == FREE) continue;
        bool waited = c != state.viewer && now >= c->deadline;
        unsigned n = 0;
        for (; n < STEP_MESSAGES && enabled && !waited && !c->failed; ++n) {
            /* Finish the current frame before inserting a control reply.
             * BlockAfter holds later input until then. SyncNext lets just
             * one complete message (possibly spanning polls) take effect. */
            bool sync = c == state.viewer && state.fence == WAIT_NEXT;
            if (c == state.viewer && (state.send_eocu || state.refresh.width ||
                                      state.fence == SEND_FENCE || state.fence == FLUSH_FENCE))
                break;
            if (!message(c)) break;
            if (sync && c->phase == MESSAGE && !c->skip) state.fence = SEND_FENCE;
        }
        if (c == state.viewer && n == STEP_MESSAGES && !c->failed) state.more_messages = true;
        if (!enabled || waited || c->failed) drop(c);
    }
    if (state.viewer) {
        uint64_t until = time_us() + POLL_US;
        flush();
        while (!state.viewer->failed && update_step()) {
            if (state.send_length - state.send_sent >= FLUSH_CHUNK || !room()) flush();
            if (time_us() >= until) break;
        }
        flush();
    }
    /* Update the Remote screen when the viewer changes. */
    if (state.peer.addr != state.shown_peer.addr) {
        state.shown_peer = state.peer;
        if (state.on) page_host_remote_changed();
    }
}

/* Turning on and off; the poll opens and closes the port and drops the
 * viewer, who may be the one pressing the button. */

const char *remote_desktop_peer(void) {
    return state.on && state.shown_peer.addr ? ip4addr_ntoa(&state.shown_peer) : 0;
}

bool remote_desktop_on(void) { return state.on; }

bool remote_desktop_set(bool on) {
    if (!state.desktop) return !on;
    if (!on) {
        /* The poll owns the close. A quick off/on still ends these sessions. */
        for (unsigned i = 0; i < CLIENTS; ++i) state.clients[i].failed = true;
        file_server_disconnect();
        telnet_disconnect();
    }
    state.on = on;
    return true;
}

void remote_desktop_boot(void) {
    if (!state.desktop) return;
    state.on = true;
    page_host_remote_changed();
}

void remote_desktop_init(const struct framebuffer *desktop) {
    memset(&state, 0, sizeof(state));
    if (!desktop || desktop->format != PIXEL_XRGB8888 || desktop->turned || !desktop->width ||
        !desktop->height || desktop->stride != desktop->width * 4)
        return;
    uint64_t columns = (desktop->width + TILE - 1) / TILE;
    uint64_t rows = (desktop->height + TILE - 1) / TILE;
    if (columns * rows > TILES_MAX) return;
    state.desktop = desktop;
    state.width = desktop->width;
    state.height = desktop->height;
    state.columns = (unsigned)columns;
    state.rows = (unsigned)rows;
    state.tiles = state.columns * state.rows;
}
