#ifndef SOS2_VNC_H
#define SOS2_VNC_H
#include "boot/layout.h"
#include "deflate.h"
#include "desktop.h"
#include "desktop/display.h"
#include "jpeg.h"
#include "server.h"
#include "wire.h"

/* The VNC server (desktop.h). CPU 0 runs the protocol in the network poll
 * (desktop.c); vnc_update.c finds what changed and plans how it goes to the
 * viewer, vnc_encode.c writes the rectangles.
 *
 * The display's damage says which 16-pixel tiles to compare with the
 * viewer's copy (the shadow). Capture the changes together, then plan and
 * encode entirely from that copy. A new presentation during compression
 * or a wait for TCP belongs to the next update.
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
    /* The desktop's composition at most (kernel/boot/layout.h), whose sides are
     * at least USER_SURFACE_WIDTH_MIN and SCREEN_HEIGHT pixels: its tiles,
     * whole or cut at its edges. */
    TILES_MAX = SOS2_DESKTOP_PIXELS / (TILE * TILE) +
                SOS2_DESKTOP_PIXELS / (USER_SURFACE_WIDTH_MIN * TILE) +
                SOS2_DESKTOP_PIXELS / (SCREEN_HEIGHT * TILE) + 1,
    /* A viewer and one more connection, which becomes the viewer once its
     * handshake ends. */
    CLIENTS = 2,
    /* A connection's received bytes: its handshake's, then, as the kernel's
     * sockets hold theirs (network.c), all that TCP's window lets a viewer
     * send before the poll reads it, so that none is refused: lwIP offers
     * refused bytes again only four times a second. */
    HANDSHAKE_BYTES = 4096,
    VIEWER_BYTES = TCP_WND,
    /* A Tight/ZRLE rectangle's worst-case size in vnc.send. */
    COMPACT_MAX = 3,
    TIGHT_BYTES_MAX = 12 + 3 + 256 * 4 + COMPACT_MAX + DEFLATE_PIECE_MAX + DEFLATE_SLACK,
    /* Coalesce small rectangles up to FLUSH_CHUNK before handing to TCP. */
    FLUSH_CHUNK = 16 * 1024,
    /* What waits to go, as much as TCP's own buffer holds (room), and one
     * worst-case rectangle after it. */
    SEND_BYTES = TCP_SND_BUF + TIGHT_BYTES_MAX,
    SCROLLS = 4,
    /* Palette colour lookup hash table of 2^SLOT_BITS entries. */
    SLOT_BITS = 10
};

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
    struct network_client net; /* its ring: handshake, or the viewer's (vnc.received) */
    enum phase phase;
    unsigned minor; /* RFB 3.3, 3.7 or 3.8 */
    uint64_t deadline;
    unsigned skip;      /* bytes of a message to pass over */
    unsigned encodings; /* of SetEncodings, still to come */
    uint8_t handshake[HANDSHAKE_BYTES];
};

/* The viewer's pixels: each channel's value at its place, by the desktop's
 * 8-bit one, the pixel's first byte the lowest. */
struct format {
    unsigned bytes;        /* a pixel's: 1, 2 or 4 */
    unsigned cbytes, skip; /* a ZRLE CPIXEL's, and how many of the pixel's come before them */
    bool native;
    bool tpixel; /* 32 bits of depth 24: Tight sends red, green, blue bytes, or JPEG */
    uint32_t channel[3][256]; /* red's, green's, blue's */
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

extern struct vnc {
    const struct framebuffer *desktop;
    unsigned width, height, columns, rows, tiles;
    struct tcp_pcb *listener;
    uint64_t now;
    struct client clients[CLIENTS];
    /* The viewer's address, and what the desktop last told of it. */
    ip4_addr_t peer, shown_peer;

    /* From here on it is all the viewer's, and zero as one begins. */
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
    struct jpeg_progress jpeg_progress;
    struct tile photo; /* candidate for a single large JPEG, in tiles */
    struct tile picture; /* repeating large damage, in tiles */
    uint64_t picture_at;
    bool moving;
    /* Palette lookup: colour to index + 1, by hash. */
    uint16_t slots[1 << SLOT_BITS];

    enum { IDLE, SCAN, CLASSIFY, ENCODE_PHOTO, SEND } stage;

    unsigned at, sub_x, sub_y;
    /* Scrolls to come, and those the shadow has had whose CopyRects wait for
     * the update's first bytes, rect where their pixels went; SCROLLS in all. */
    struct user_surface_scroll scrolls[SCROLLS], copies[SCROLLS];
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
} vnc;

static inline uint8_t *put_rect(uint8_t *out, unsigned x, unsigned y, unsigned width,
                                unsigned height, uint32_t encoding) {
    return put_be32(put_be16(put_be16(put_be16(put_be16(out, x), y), width), height), encoding);
}

static inline uint32_t *shadow_row(unsigned x, unsigned y) {
    return vnc.shadow + (size_t)y * vnc.width + x;
}

static inline struct tile intersect(struct tile a, struct tile b) {
    unsigned x = a.x > b.x ? a.x : b.x, y = a.y > b.y ? a.y : b.y;
    unsigned right = a.x + a.width, bottom = a.y + a.height;
    if (right > b.x + b.width) right = b.x + b.width;
    if (bottom > b.y + b.height) bottom = b.y + b.height;
    if (right <= x || bottom <= y) return (struct tile){0};
    return (struct tile){x, y, right - x, bottom - y};
}

static inline bool whole_screen(struct tile t) {
    return t.width == vnc.width && t.height == vnc.height;
}

/* Whether another worst-case rectangle fits in vnc.send while keeping
 * queued bytes within TCP_SND_BUF. */
static inline bool room(void) { return vnc.send_length <= TCP_SND_BUF; }

/* vnc_update.c: what changed, and how it goes to the viewer. */
void vnc_mark(unsigned x, unsigned y, unsigned width, unsigned height, uint8_t level);
/* A non-incremental request can join the scan until capture. A pending
 * patch can satisfy it unless the desktop changed since capture. True if
 * it needs one more update after the one in the making. */
bool vnc_mark_forced(struct tile);
/* The compared tiles go back to be compared again. */
void vnc_scan_again(void);
/* One step from control messages through capture and encoding. False
 * when nothing can proceed until the viewer asks, the desktop changes
 * or the send buffer drains. */
bool vnc_update_step(void);
void vnc_flush(void); /* hands TCP what waits in vnc.send */

/* vnc_encode.c: a rectangle of the shadow after what waits in vnc.send (the
 * callers see to the room), or at out, returning its end. */
void vnc_send_raw(struct tile);
void vnc_send_zrle(struct tile);
/* Encode one lossless Tight rectangle. With LastRect an oversized block
 * can be split into strips if its colours don't fit a palette: false then. */
bool vnc_send_tight(struct tile, bool check_solid);
uint8_t *vnc_put_jpeg(uint8_t *out, struct tile photo, const uint8_t *data, size_t length);
uint8_t *vnc_hextile(uint8_t *out, struct tile); /* a tile of TILE pixels, or cut */
bool vnc_rect_is_solid(struct tile, uint32_t *colour);
#endif
