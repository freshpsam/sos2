#include "vnc.h"
#include "desktop/keyboard.h"
#include "desktop/page_host.h"
#include "platform.h"
#include "memory/vm.h"

struct vnc vnc CPU_PRIVATE;

enum {
    POLL_US = 3000,
    STEP_MESSAGES = 64,
    HANDSHAKE_US = 10000000,
    VIEWER_PAGES = PAGES(VIEWER_BYTES),
    SEND_PAGES = PAGES(SEND_BYTES),
    DEFLATE_PAGES = PAGES(DEFLATE_MEMORY)
};

static const uint8_t native_format[16] = {32, 24, 0, 1, 0, 255, 0, 255, 0, 255, 16, 8, 0};

static unsigned shadow_pages(void) {
    return PAGES((size_t)vnc.width * vnc.height * 4);
}

unsigned remote_desktop_held_pages(void) {
    return vnc.viewer ? shadow_pages() + VIEWER_PAGES + SEND_PAGES + DEFLATE_PAGES : 0;
}

/* SetPixelFormat's 16 bytes: true colour of 8, 16 or 32 bits, any shifts and
 * maxima. False for what the server does not send (a colour map). */
static bool format_set(struct format *f, const uint8_t *p) {
    unsigned bits = p[0], maxima[3] = {be16(p + 4), be16(p + 6), be16(p + 8)};
    if ((bits != 8 && bits != 16 && bits != 32) || !p[3]) return false;
    for (unsigned i = 0; i < 3; ++i)
        if (p[10 + i] >= bits || (uint64_t)maxima[i] << p[10 + i] >> bits) return false;
    f->bytes = bits / 8;
    f->native = !memcmp(p, native_format, 13);
    f->tpixel = bits == 32 && p[1] == 24 && maxima[0] == 255 && maxima[1] == 255 &&
                maxima[2] == 255;
    uint32_t mask = (uint32_t)maxima[0] << p[10] | (uint32_t)maxima[1] << p[11] |
                    (uint32_t)maxima[2] << p[12];
    /* A CPIXEL leaves out the byte that no channel reaches, the highest or
     * the lowest: the pixel's last in memory, or its first. */
    bool big = p[2], low3 = !(mask & 0xff000000u);
    bool three = bits == 32 && p[1] <= 24 && (low3 || !(mask & 0xffu));
    f->cbytes = three ? 3 : f->bytes;
    f->skip = three && low3 == big;
    for (unsigned c = 0; c < 3; ++c)
        for (unsigned i = 0; i < 256; ++i) {
            uint32_t value = (i * maxima[c] + 127) / 255 << p[10 + c];
            f->channel[c][i] = big ? __builtin_bswap32(value) >> (32 - bits) : value;
        }
    return true;
}

static struct tile screen(void) { return (struct tile){0, 0, vnc.width, vnc.height}; }

static struct tile request_area(const uint8_t *b) {
    return intersect((struct tile){be16(b + 2), be16(b + 4), be16(b + 6), be16(b + 8)},
                     screen());
}

bool remote_desktop_connected(void) { return vnc.viewer != 0; }

bool remote_desktop_busy(void) {
    if (!vnc.viewer || vnc.viewer->net.failed) return false;
    if (vnc.more_messages) return true;
    if (vnc.stage == IDLE) {
        if (vnc.fence == WAIT_NEXT || vnc.fence == FLUSH_FENCE) return false;
        if (vnc.send_eocu || vnc.fence == SEND_FENCE) return room();
        return (vnc.requested || vnc.continuous) && vnc.damaged;
    }
    return (vnc.stage == SCAN && vnc.at < vnc.tiles) || room();
}

bool remote_desktop_waiting(void) {
    if (!vnc.viewer || vnc.viewer->net.failed || !vnc.viewer->net.pcb) return false;
    return vnc.stage != IDLE || vnc.send_sent < vnc.send_length ||
           tcp_sndqueuelen(vnc.viewer->net.pcb) != 0;
}

/* Input. */

/* A keysym's key, as virtio-input numbers keys (user_abi.h); shift: 1 or
 * 0 when the key's character needs Shift so, -1 when Shift is the
 * viewer's. 0 for keys the desktop has none for. A viewer sends characters,
 * with its own layout, Shift and Caps Lock already applied: they become the
 * key they are on, on the US layout pages are told. */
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
    if (keysym >= 0x20 && keysym <= 0x7e) return key_of((char)keysym, shift);
    /* The keypad's digits and signs, as the main keys'. */
    if (keysym >= 0xffaa && keysym <= 0xffb9 && keysym != 0xffac)
        return key_of((char)(keysym - 0xff80), shift);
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

static void key(unsigned code, bool down, int shift) {
    bool was = vnc.held[code];
    /* A release without its press, or a held modifier repeating. */
    if (!code || (!down && !was) || (down && was && key_is_modifier(code))) return;
    vnc.held[code] = down;
    unsigned held = key_modifiers(vnc.held);
    if (shift >= 0) held = (held & ~(unsigned)USER_KEY_SHIFT) | (shift ? USER_KEY_SHIFT : 0);
    page_host_remote_key(&(struct user_event){.type = USER_EVENT_KEY,
                                              .flags = (down ? USER_EVENT_DOWN : 0) |
                                                       (down && was ? USER_EVENT_REPEAT : 0),
                                              .modifiers = held,
                                              .code = code});
}

static void pointer(unsigned buttons, unsigned x, unsigned y) {
    /* The viewer's pixel in the desktop's coordinates. */
    const struct framebuffer *d = vnc.desktop;
    if (x >= vnc.width) x = vnc.width - 1;
    if (y >= vnc.height) y = vnc.height - 1;
    struct pointer_event event = {(uint32_t)((uint64_t)x * gfx_columns(d) / vnc.width),
                                  (uint32_t)((uint64_t)y * gfx_rows(d) / vnc.height),
                                  buttons & 1, false};
    /* Buttons 4 and 5 are the wheel's steps, up and down. */
    unsigned pressed = buttons & ~(unsigned)vnc.buttons;
    vnc.buttons = (uint8_t)buttons;
    page_host_remote_pointer(&event, pressed & 8 ? 1 : pressed & 16 ? -1 : 0);
}

/* Connections. */

/* A viewer's buffers: the copy of what it has, what it sent, what goes to
 * it, and the zlib stream's memory. */
static void buffers_free(void) {
    if (vnc.shadow) vm_cpu_free(vnc.shadow, shadow_pages());
    if (vnc.received) vm_cpu_free(vnc.received, VIEWER_PAGES);
    if (vnc.send) vm_cpu_free(vnc.send, SEND_PAGES);
    if (vnc.deflate.buffer) vm_cpu_free(vnc.deflate.buffer, DEFLATE_PAGES);
    vnc.shadow = 0;
    vnc.received = vnc.send = vnc.deflate.buffer = 0;
}

static void viewer_end(void) {
    for (unsigned code = 1; code < 256; ++code) key(code, false, -1);
    if (vnc.buttons & 1) page_host_remote_pointer(&(struct pointer_event){.cancelled = true}, 0);
    vnc.buttons = 0;
    buffers_free();
    vnc.viewer = 0;
    ip4_addr_set_zero(&vnc.peer);
}

static void drop(struct client *c) {
    network_client_end(&c->net);
    if (c == vnc.viewer) viewer_end();
    c->phase = FREE;
}

/* The client's handshake is done: it is the viewer, in place of the last. */
static void viewer_begin(struct client *c) {
    if (vnc.viewer) drop(vnc.viewer);
    memset((char *)&vnc + offsetof(struct vnc, viewer), 0,
           sizeof(vnc) - offsetof(struct vnc, viewer));
    vnc.shadow = vm_cpu_alloc(shadow_pages());
    vnc.received = vm_cpu_alloc(VIEWER_PAGES);
    vnc.send = vm_cpu_alloc(SEND_PAGES);
    vnc.deflate.buffer = vm_cpu_alloc(DEFLATE_PAGES);
    if (!vnc.shadow || !vnc.received || !vnc.send || !vnc.deflate.buffer) {
        buffers_free();
        c->net.failed = true;
        return;
    }
    deflate_init(&vnc.deflate, vnc.deflate.buffer);
    /* RFC 6928 IW10: lwIP starts at 3 MSS (4380 B), adding two extra RTTs to
     * the first frame on remote links. */
    if (c->net.pcb && c->net.pcb->cwnd < (tcpwnd_size_t)(10u * c->net.pcb->mss))
        c->net.pcb->cwnd = (tcpwnd_size_t)(10u * c->net.pcb->mss);
    /* What came behind the handshake moves to the viewer's ring. */
    struct ring in = {.data = vnc.received, .size = VIEWER_BYTES};
    for (unsigned n; (n = ring_run(&c->net.in)); ring_drop(&c->net.in, n))
        ring_put(&in, c->net.in.data + c->net.in.head, n);
    c->net.in = in;
    vnc.viewer = c;
    ip4_addr_copy(vnc.peer, *ip_2_ip4(&c->net.pcb->remote_ip));
    (void)format_set(&vnc.format, native_format);
    vnc.wanted = (struct encodings){.encoding = ENCODING_RAW, .quality = -1};
    vnc.region = screen();
    vnc_mark(0, 0, vnc.width, vnc.height, FORCED);
    /* A page reaches the desktop's picture only while a viewer watches
     * (kernel/desktop/page_host.c, compose). */
    page_host_redraw();
    uint8_t init[24 + 4], *out = put_be16(put_be16(init, vnc.width), vnc.height);
    memcpy(out, native_format, 16);
    out = put_be32(out + 16, 4);
    memcpy(out, "SOS2", 4);
    network_client_reply(&c->net, init, sizeof(init));
    c->phase = MESSAGE;
}

/* A SetEncodings message read whole: raw when it named no compressed encoding. */
static void encodings_take(void) {
    vnc.wanted = vnc.reading;
    if (vnc.wanted.encoding < 0) vnc.wanted.encoding = ENCODING_RAW;
    if (vnc.wanted.fence && !vnc.fence_announced) {
        vnc.fence_announced = true;
        vnc.fence = SEND_FENCE;
        vnc.fence_flags = FENCE_REQUEST;
        vnc.fence_len = 0;
    }
    if (vnc.wanted.continuous && !vnc.continuous_announced) {
        vnc.continuous_announced = true;
        vnc.send_eocu = true;
    }
}

/* The client's next message, or handshake step, once all of it has come;
 * false when there is none to act on yet. */
static bool message(struct client *c) {
    static const uint8_t sizes[] = {20, 0, 4, 10, 8, 6, 8}; /* by message type */
    const struct ring *in = &c->net.in;
    uint8_t b[20];
    if (c->skip) {
        unsigned length = c->skip < in->count ? c->skip : in->count;
        network_client_skip(&c->net, length);
        c->skip -= length;
        return length != 0;
    }
    switch (c->phase) {
        case VERSION:
            if (!network_client_take(&c->net, b, 12)) return false;
            if (memcmp(b, "RFB 003.", 8) || b[11] != '\n' || b[8] < '0' || b[8] > '9' ||
                b[9] < '0' || b[9] > '9' || b[10] < '0' || b[10] > '9') {
                c->net.failed = true;
                return false;
            }
            c->minor = (b[8] - '0') * 100u + (b[9] - '0') * 10u + (b[10] - '0');
            /* Security type None (RFC 6143 7.1.2). 3.3 has the server name
             * it; 3.7 and 3.8 offer it, and only 3.8 sends SecurityResult. */
            if (c->minor < 7) {
                network_client_reply(&c->net, (const uint8_t[]){0, 0, 0, 1}, 4);
                c->phase = CLIENT_INIT;
            } else {
                network_client_reply(&c->net, (const uint8_t[]){1, 1}, 2);
                c->phase = SECURITY;
            }
            return true;
        case SECURITY:
            if (!network_client_take(&c->net, b, 1)) return false;
            if (b[0] != 1) c->net.failed = true;
            else {
                if (c->minor >= 8) network_client_reply(&c->net, (const uint8_t[]){0, 0, 0, 0}, 4);
                c->phase = CLIENT_INIT;
            }
            return true;
        case CLIENT_INIT:
            if (!network_client_take(&c->net, b, 1)) return false;
            viewer_begin(c);
            return true;
        case ENCODINGS: {
            if (!network_client_take(&c->net, b, 4)) return false;
            uint32_t encoding = be32(b), level = encoding - (uint32_t)ENCODING_QUALITY;
            if (encoding == ENCODING_COPYRECT) vnc.reading.copyrect = true;
            else if (encoding == (uint32_t)ENCODING_LASTRECT) vnc.reading.lastrect = true;
            else if (encoding == (uint32_t)ENCODING_FENCE) vnc.reading.fence = true;
            else if (encoding == (uint32_t)ENCODING_CONTINUOUS) vnc.reading.continuous = true;
            else if (level <= 9) vnc.reading.quality = (int)level;
            else if (vnc.reading.encoding < 0 &&
                     (encoding == ENCODING_TIGHT || encoding == ENCODING_ZRLE ||
                      encoding == ENCODING_HEXTILE))
                vnc.reading.encoding = (int)encoding;
            if (!--c->encodings) {
                encodings_take();
                c->phase = MESSAGE;
            }
            return true;
        }
        case MESSAGE: break;
        default: return false;
    }
    if (!in->count) return false;
    unsigned type = in->data[in->head];
    if (type == 150) { /* EnableContinuousUpdates */
        if (!network_client_take(&c->net, b, 10)) return false;
        /* Pixels outside a partial subscription may never have been sent,
         * including the unseen part of a tile on the subscription edge. */
        bool partial = vnc.continuous && !whole_screen(vnc.region);
        vnc.continuous = b[1] != 0;
        vnc.region = vnc.continuous ? request_area(b) : screen();
        if (vnc.stage == SCAN && !vnc.refreshing) vnc_scan_again();
        if (partial)
            vnc_mark(vnc.region.x, vnc.region.y, vnc.region.width, vnc.region.height, FORCED);
        if (vnc.continuous) {
            vnc.requested = vnc.requested_again = false;
            vnc.damaged = true;
        } else {
            vnc.send_eocu = true;
        }
        return true;
    }
    if (type == 248) { /* Fence */
        if (in->count < 9) return false;
        unsigned len = in->data[(in->head + 8) % in->size];
        if (len > sizeof(vnc.fence_payload)) {
            c->net.failed = true;
            return false;
        }
        if (in->count < 9 + len) return false;
        if (vnc.fence == WAIT_NEXT) { /* SyncNext followed by another fence */
            vnc.fence = SEND_FENCE;
            return false;
        }
        (void)network_client_take(&c->net, b, 9);
        if (len) (void)network_client_take(&c->net, vnc.fence_payload, len);
        uint32_t flags = be32(b + 4);
        if (flags & FENCE_REQUEST) {
            vnc.fence_flags = flags & (FENCE_BLOCK_BEFORE | FENCE_BLOCK_AFTER | FENCE_SYNC_NEXT);
            vnc.fence_len = (uint8_t)len;
            vnc.fence = flags & FENCE_SYNC_NEXT ? WAIT_NEXT : SEND_FENCE;
        }
        return true;
    }
    if (type >= sizeof(sizes) || !sizes[type]) {
        c->net.failed = true;
        return false;
    }
    if (!network_client_take(&c->net, b, sizes[type])) return false;
    switch (type) {
        case 0: /* SetPixelFormat */
            if (!format_set(&vnc.wanted_format, b + 4)) c->net.failed = true;
            vnc.format_wanted = true;
            break;
        case 2: /* SetEncodings */
            vnc.reading = (struct encodings){.encoding = -1, .quality = -1};
            c->encodings = be16(b + 2);
            if (c->encodings) c->phase = ENCODINGS;
            else encodings_take();
            break;
        case 3: /* FramebufferUpdateRequest; not incremental: the region whole */
            if (vnc.continuous) {
                if (!b[1]) {
                    vnc.refresh = request_area(b);
                    if (vnc.refresh.width) vnc.damaged = true;
                }
                break;
            }
            if (!b[1]) {
                /* A move still to send may take pixels from that region, which
                 * the viewer no longer has: all of the screen, then. */
                if (vnc.copy_count) {
                    vnc_scan_again();
                    vnc.copy_count = 0;
                    vnc_mark(0, 0, vnc.width, vnc.height, FORCED);
                } else if (!vnc_mark_forced(request_area(b))) break;
            }
            if (vnc.stage == IDLE) vnc.requested = true;
            else vnc.requested_again = true;
            break;
        case 4: { /* KeyEvent */
            int shift;
            unsigned code = key_code(be32(b + 4), &shift);
            key(code, b[1] != 0, shift);
            break;
        }
        case 5: /* PointerEvent: drop pure motion immediately superseded in the ring */
            if (b[1] == vnc.buttons && !(b[1] & 24) && in->count >= 6 &&
                in->data[in->head] == 5 && in->data[(in->head + 1) % in->size] == b[1])
                break;
            pointer(b[1], be16(b + 2), be16(b + 4));
            break;
        default: /* ClientCutText: the desktop has no clipboard */ c->skip = be32(b + 4); break;
    }
    return true;
}

/* Take a connection while a place is free. */
static err_t accepted(void *, struct tcp_pcb *pcb, err_t error) {
    if (error != ERR_OK || !pcb) return ERR_VAL;
    struct client *c = 0;
    for (unsigned i = 0; i < CLIENTS && !c; ++i)
        if (vnc.clients[i].phase == FREE) c = &vnc.clients[i];
    if (!c) return ERR_MEM;
    network_client_begin(&c->net, pcb, c->handshake, HANDSHAKE_BYTES);
    c->phase = VERSION;
    c->deadline = vnc.now + HANDSHAKE_US;
    c->skip = c->encodings = 0;
    network_client_reply(&c->net, "RFB 003.008\n", 12);
    return ERR_OK;
}

static void send_updates(void) {
    uint64_t until = time_us() + POLL_US;
    vnc_flush();
    while (!vnc.viewer->net.failed && time_us() < until && vnc_update_step())
        if (vnc.send_length - vnc.send_sent >= FLUSH_CHUNK || !room()) vnc_flush();
    vnc_flush();
}

void remote_desktop_poll(uint64_t now, bool addressed) {
    vnc.now = now;
    network_listen(&vnc.listener, addressed, REMOTE_DESKTOP_PORT, accepted, 0);
    vnc.more_messages = false;
    for (unsigned i = 0; i < CLIENTS; ++i) {
        struct client *c = &vnc.clients[i];
        if (c->phase == FREE) continue;
        if (c->net.ended) c->net.failed = true;
        bool waited = c != vnc.viewer && now >= c->deadline;
        unsigned n = 0;
        for (; n < STEP_MESSAGES && addressed && !waited && !c->net.failed; ++n) {
            /* Finish the current frame before inserting a control reply.
             * BlockAfter holds later input until then. SyncNext lets just
             * one complete message (possibly spanning polls) take effect. */
            bool sync = c == vnc.viewer && vnc.fence == WAIT_NEXT;
            if (c == vnc.viewer && (vnc.send_eocu || vnc.refresh.width ||
                                    vnc.fence == SEND_FENCE || vnc.fence == FLUSH_FENCE))
                break;
            if (!message(c)) break;
            if (sync && c->phase == MESSAGE && !c->skip) vnc.fence = SEND_FENCE;
        }
        if (c == vnc.viewer && n == STEP_MESSAGES && !c->net.failed) vnc.more_messages = true;
        if (!addressed || waited || c->net.failed) drop(c);
    }
    if (vnc.viewer) send_updates();
    /* Update the Remote screen when the viewer changes. */
    if (vnc.peer.addr != vnc.shown_peer.addr) {
        vnc.shown_peer = vnc.peer;
        page_host_remote_changed();
    }
}

const char *remote_desktop_peer(void) {
    return vnc.shown_peer.addr ? ip4addr_ntoa(&vnc.shown_peer) : 0;
}

bool remote_desktop_available(void) { return vnc.desktop != 0; }

static void set_desktop(const struct framebuffer *desktop) {
    vnc.desktop = NULL;
    if (!desktop || desktop->format != PIXEL_XRGB8888 || desktop->turned || !desktop->width ||
        !desktop->height || desktop->stride != desktop->width * 4)
        return;
    uint64_t columns = (desktop->width + TILE - 1) / TILE;
    uint64_t rows = (desktop->height + TILE - 1) / TILE;
    if (columns * rows > TILES_MAX) return;
    vnc.desktop = desktop;
    vnc.width = desktop->width;
    vnc.height = desktop->height;
    vnc.columns = (unsigned)columns;
    vnc.rows = (unsigned)rows;
    vnc.tiles = vnc.columns * vnc.rows;
}

void remote_desktop_init(const struct framebuffer *desktop) { set_desktop(desktop); }

void remote_desktop_resize(void) {
    /* Free the shadow at its old dimensions. Leave the listener and any
     * connection still negotiating its initial screen size alone. */
    if (vnc.viewer) drop(vnc.viewer);
    set_desktop(vnc.desktop);
}
