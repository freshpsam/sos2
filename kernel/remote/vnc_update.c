#include "vnc.h"
#include <string.h>

enum {
    ZRLE_SPAN = ZRLE_TILE / TILE,
    /* Tiles compared, or sent as Hextile, per step. */
    STEP_TILES = 128,
    /* Tight limits rectangles to 2048 pixels across. A JPEG header costs
     * about 600 bytes, so bridge small gaps and keep small photos lossless.
     * Only separate large fills to avoid splitting text at spaces. */
    RUN_TILES_MAX = 2048 / TILE,
    PHOTO_GAP = 2,
    PHOTO_MIN_TILES = 6,
    LARGE_PHOTO_MIN_TILES = 128,
    MOTION_GAP_US = 150000,
    MOTION_SAMPLES = 64,
    SOLID_MIN_TILES = 4,
    /* Keep small runs of background in the exposed strip's text rectangles. */
    SCROLL_SOLID_MIN_TILES = 16,
    JPEG_MAX_ROWS = 16,
    /* Budget one byte per pixel in the shared JPEG scratch buffer for
     * planned rectangles. Noisy images can still fall back to lossless. */
    JPEG_MAX_TILES = DEFLATE_PIECE_MAX / (TILE * TILE),
    RAW_RECT_BYTES = 65536
};

_Static_assert(RUN_TILES_MAX * TILE * TILE * 4 <= DEFLATE_PIECE_MAX, "a row run must fit a piece");

/* TightVNC's JPEG qualities for the levels. */
static const uint8_t jpeg_qualities[10] = {5, 10, 15, 25, 37, 50, 60, 70, 75, 80};

static const uint32_t *desktop_row(unsigned x, unsigned y) {
    return (const uint32_t *)vnc.desktop->pixels + (size_t)y * vnc.width + x;
}

/* Damage. */

void vnc_mark(unsigned x, unsigned y, unsigned width, unsigned height, uint8_t level) {
    if (x >= vnc.width || y >= vnc.height || !width || !height) return;
    if (width > vnc.width - x) width = vnc.width - x;
    if (height > vnc.height - y) height = vnc.height - y;
    for (unsigned row = y / TILE; row <= (y + height - 1) / TILE; ++row)
        for (unsigned column = x / TILE; column <= (x + width - 1) / TILE; ++column) {
            uint8_t *tile = &vnc.dirty[row * vnc.columns + column];
            if (*tile < level) *tile = level;
        }
    vnc.damaged = true;
}

bool vnc_mark_forced(struct tile r) {
    if (!r.width) return false;
    bool later = false;
    for (unsigned row = r.y / TILE; row <= (r.y + r.height - 1) / TILE; ++row)
        for (unsigned column = r.x / TILE; column <= (r.x + r.width - 1) / TILE; ++column) {
            unsigned i = row * vnc.columns + column;
            if (vnc.sending[i] && !vnc.dirty[i]) continue;
            vnc.dirty[i] = FORCED;
            if (vnc.stage != SCAN) later = true;
            else if (i < vnc.at) vnc.damaged = true;
        }
    if (later) vnc.damaged = true;
    return later;
}

void remote_desktop_damage(const struct framebuffer *source, unsigned x, unsigned y, unsigned width,
                           unsigned height) {
    if (!vnc.viewer || source != vnc.desktop) return;
    vnc_mark(x, y, width, height, DIRTY);
    /* The browser presents the video's rectangle on each new frame.
     * Ignore small controls and full desktop repaints. */
    if (width < 128 || height < 96 || x >= vnc.width || y >= vnc.height ||
        width > vnc.width - x || height > vnc.height - y)
        return;
    if (width == vnc.width && height == vnc.height) {
        vnc.picture.width = 0;
        vnc.moving = false;
        return;
    }
    struct tile t = {x / TILE, y / TILE, (x + width + TILE - 1) / TILE - x / TILE,
                     (y + height + TILE - 1) / TILE - y / TILE};
    vnc.moving = vnc.now - vnc.picture_at < MOTION_GAP_US && !memcmp(&vnc.picture, &t, sizeof(t));
    vnc.picture = t;
    vnc.picture_at = vnc.now;
}

void vnc_scan_again(void) {
    for (unsigned i = 0; i < vnc.tiles; ++i) {
        uint8_t level = vnc.sending[i] & LEVEL;
        if (vnc.dirty[i] < level) vnc.dirty[i] = level;
        vnc.sending[i] = CLEAN;
    }
    vnc.stage = IDLE;
    vnc.damaged = true;
}

void remote_desktop_scroll(const struct user_surface_scroll *scroll, unsigned top) {
    if (!vnc.viewer || top >= vnc.height || scroll->rect.y >= vnc.height - top) return;
    struct user_surface_scroll s = *scroll;
    s.rect.y += top;
    if (!pixel_scroll_valid(&s, vnc.width, vnc.height)) return;
    /* The desktop holds the scrolled pixels now, the display's damage for
     * them comes over the next turns: an update started between the two
     * would send the move without the strip it exposed. */
    vnc_mark(s.rect.x, s.rect.y, s.rect.width, s.rect.height, DIRTY);
    if (!vnc.wanted.copyrect) return;
    if (vnc.scroll_count) {
        struct user_surface_scroll *last = &vnc.scrolls[vnc.scroll_count - 1];
        if (last->rect.x == s.rect.x && last->rect.y == s.rect.y &&
            last->rect.width == s.rect.width && last->rect.height == s.rect.height) {
            int64_t dx = (int64_t)last->dx + s.dx, dy = (int64_t)last->dy + s.dy;
            if ((!dx && !dy) || dx <= -(int64_t)s.rect.width || dx >= (int64_t)s.rect.width ||
                dy <= -(int64_t)s.rect.height || dy >= (int64_t)s.rect.height)
                --vnc.scroll_count;
            else {
                last->dx = (int32_t)dx;
                last->dy = (int32_t)dy;
            }
            if (vnc.stage == SCAN && vnc.current.copyrect) vnc_scan_again();
            return;
        }
    }
    if (vnc.scroll_count + vnc.copy_count == SCROLLS) return;
    vnc.scrolls[vnc.scroll_count++] = s;
    /* Tiles found changed before the move may be the moved ones. */
    if (vnc.stage == SCAN && vnc.current.copyrect) vnc_scan_again();
}

/* Sending. */

void vnc_flush(void) {
    struct client *c = vnc.viewer;
    if (!c || c->net.failed || !c->net.pcb || vnc.send_sent == vnc.send_length) return;
    /* Keep small updates together even when encoding spans polls. */
    if (vnc.stage == SEND && !vnc.send_sent && vnc.send_length < FLUSH_CHUNK)
        return;
    int sent = network_send(c->net.pcb, vnc.send + vnc.send_sent, vnc.send_length - vnc.send_sent);
    if (sent < 0) {
        c->net.failed = true;
        return;
    }
    vnc.send_sent += (unsigned)sent;
    if (vnc.send_sent == vnc.send_length) {
        vnc.send_sent = vnc.send_length = 0;
        if (vnc.fence == FLUSH_FENCE) {
            vnc.fence = NO_FENCE;
            vnc.more_messages |= c->net.in.count != 0;
        }
    } else if (vnc.send_sent >= FLUSH_CHUNK) {
        /* A large JPEG can fill the queue. Don't shift the entire backlog
         * for every ACK. Keep the copy word-aligned on ARM (memory.c). */
        unsigned drop = vnc.send_sent & ~3u;
        vnc.send_length -= drop;
        vnc.send_sent -= drop;
        memmove(vnc.send, vnc.send + drop, vnc.send_length);
    }
}

static struct tile tile_box(unsigned col, unsigned row, unsigned w_tiles, unsigned h_tiles) {
    return intersect((struct tile){col * TILE, row * TILE, w_tiles * TILE, h_tiles * TILE},
                     vnc.area);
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
    uint32_t first = *shadow_row(t.x, t.y) & 0xffffffu;
    bool solid = true;
    unsigned same = 0;
    unsigned total = t.width > 1 && t.height > 1 ? (t.width - 1) * (t.height - 1) : 0;
    unsigned enough = 2 * total;
    bool maybe_photo = check_photo && total >= 16;
    const uint32_t *prev = 0;
    for (unsigned row = 0; row < t.height; ++row) {
        const uint32_t *pixels = shadow_row(t.x, t.y + row);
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
                uint32_t p = pixels[x];
                same += !(((p ^ pixels[x - 1]) | (p ^ prev[x])) & 0xffffffu);
            }
            if (5 * same >= enough) {
                maybe_photo = false;
                if (!solid) return level;
            } else if (5 * (same + (t.height - row - 1) * (t.width - 1)) < enough)
                return level | PHOTO;
        }
        prev = pixels;
    }
    return (uint8_t)(level | (solid ? SOLID : 0) | (!solid && maybe_photo ? PHOTO : 0));
}

static void claim_box(unsigned c0, unsigned r0, unsigned w, unsigned h, uint8_t extra) {
    unsigned cols = vnc.columns;
    for (unsigned dy = 0; dy < h; ++dy)
        for (unsigned dx = 0; dx < w; ++dx)
            vnc.sending[(r0 + dy) * cols + c0 + dx] |= PLANNED;
    vnc.sending[r0 * cols + c0] |= extra;
    vnc.boxes[r0 * cols + c0].width = (uint8_t)w;
    vnc.boxes[r0 * cols + c0].height = (uint8_t)h;
}

static void clear_box(unsigned c0, unsigned r0, unsigned w, unsigned h) {
    unsigned cols = vnc.columns;
    for (unsigned dy = 0; dy < h; ++dy)
        for (unsigned dx = 0; dx < w; ++dx)
            vnc.sending[(r0 + dy) * cols + c0 + dx] = CLEAN;
}

static void bridge_photos(void) {
    unsigned cols = vnc.columns, rows = vnc.rows;
    /* Horizontal bridge across up to PHOTO_GAP non-solid tiles. */
    for (unsigned r = 0; r < rows; ++r) {
        uint8_t *s = vnc.sending + r * cols;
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
            if (vnc.sending[i] && !(vnc.sending[i] & (SOLID | PHOTO)) &&
                (vnc.sending[i - cols] & PHOTO) && (vnc.sending[i + cols] & PHOTO))
                vnc.sending[i] |= PHOTO;
        }
}

/* A viewer can paint each Tight rectangle immediately. Try one JPEG for
 * a dense moving picture, including flat background between its parts.
 * Keep text, sparse changes and scroll patches on the normal tile path. */
static struct tile large_photo(void) {
    unsigned left = vnc.columns, top = vnc.rows, right = 0, bottom = 0, photos = 0;
    for (unsigned i = 0; i < vnc.tiles; ++i) {
        if (!(vnc.sending[i] & PHOTO)) continue;
        unsigned c = i % vnc.columns, r = i / vnc.columns;
        if (left > c) left = c;
        if (top > r) top = r;
        if (right <= c) right = c + 1;
        bottom = r + 1;
        ++photos;
    }
    if (photos < LARGE_PHOTO_MIN_TILES) return (struct tile){0};
    unsigned w = right - left, h = bottom - top;
    if (w > RUN_TILES_MAX || photos * 4 < w * h * 3) return (struct tile){0};
    for (unsigned r = top; r < bottom; ++r)
        for (unsigned c = left; c < right; ++c) {
            uint8_t flags = vnc.sending[r * vnc.columns + c];
            if (flags) continue;
            uint32_t colour;
            if (!vnc_rect_is_solid(tile_box(c, r, 1, 1), &colour)) return (struct tile){0};
        }
    return (struct tile){left, top, w, h};
}

/* On a partial update the tile's origin may be outside the captured area.
 * Sample the same clipped tile that classify_tile found to be solid. */
static uint32_t solid_colour(unsigned c, unsigned r) {
    struct tile t = tile_box(c, r, 1, 1);
    return *shadow_row(t.x, t.y) & 0xffffffu;
}

static bool tile_matches(unsigned c, unsigned r, uint8_t kind, uint32_t colour) {
    uint8_t flags = vnc.sending[r * vnc.columns + c];
    if (!flags || (flags & PLANNED)) return false;
    if (!kind) return true;
    if (!(flags & kind)) return false;
    return kind != SOLID || solid_colour(c, r) == colour;
}

/* Grow each unclaimed rectangle across, then down. Tight can reserve
 * photos and same-colour fills first. A zero kind takes all remaining
 * tiles. The dimensions in boxes[] are each one byte. */
static unsigned plan_pass(uint8_t kind, unsigned max_tiles) {
    int enc = vnc.current.encoding;
    unsigned count = 0, max_width = enc == ENCODING_TIGHT ? RUN_TILES_MAX : UINT8_MAX;
    unsigned max_height = kind == PHOTO ? JPEG_MAX_ROWS : UINT8_MAX;
    unsigned min_solid = vnc.copy_count ? SCROLL_SOLID_MIN_TILES : SOLID_MIN_TILES;
    /* ZRLE budgets whole 64-pixel tiles, including the last partial ones. */
    unsigned ztiles = 0;
    if (enc == ENCODING_ZRLE) {
        ztiles = DEFLATE_PIECE_MAX / (1 + ZRLE_TILE * ZRLE_TILE * vnc.format.cbytes);
        if (ztiles * ZRLE_SPAN < max_width) max_width = ztiles * ZRLE_SPAN;
    }
    if (max_width > max_tiles) max_width = max_tiles;
    for (unsigned r = 0; r < vnc.rows; ++r)
        for (unsigned c = 0; c < vnc.columns; ++c) {
            uint8_t flags = vnc.sending[r * vnc.columns + c];
            if (!flags || (flags & PLANNED) || (kind && !(flags & kind))) continue;
            uint32_t colour = kind == SOLID ? solid_colour(c, r) : 0;
            unsigned w = 1, h = 1;
            /* Hextile's grid starts at the rectangle origin. Keep a
             * clipped left or top edge in a separate strip. */
            if (enc != ENCODING_HEXTILE || c * TILE >= vnc.area.x)
                while (c + w < vnc.columns && w < max_width && tile_matches(c + w, r, kind, colour))
                    ++w;
            unsigned rows = max_height;
            if (enc == ENCODING_ZRLE) {
                unsigned zcols = (w + ZRLE_SPAN - 1) / ZRLE_SPAN;
                unsigned allowed = ztiles / zcols * ZRLE_SPAN;
                if (allowed < rows) rows = allowed;
            } else if (enc == ENCODING_HEXTILE && r * TILE < vnc.area.y) rows = 1;
            while (r + h < vnc.rows && h < rows && w * (h + 1) <= max_tiles) {
                unsigned dx = 0;
                while (dx < w && tile_matches(c + dx, r + h, kind, colour)) ++dx;
                if (dx < w) break;
                ++h;
            }
            if (kind == PHOTO && w * h < PHOTO_MIN_TILES) {
                for (unsigned dy = 0; dy < h; ++dy)
                    for (unsigned dx = 0; dx < w; ++dx)
                        vnc.sending[(r + dy) * vnc.columns + c + dx] &= (uint8_t)~PHOTO;
                continue;
            }
            if (kind == SOLID && w * h < min_solid) continue;
            claim_box(c, r, w, h, kind == PHOTO ? USE_JPEG : 0);
            ++count;
        }
    return count;
}

/* Without LastRect the rectangle count goes out before encoding.
 * A rectangle whose JPEG cannot fit must still fit as raw pixels. */
static unsigned plan(void) {
    memset(vnc.boxes, 0, vnc.tiles * sizeof(vnc.boxes[0]));
    if (vnc.current.encoding == ENCODING_RAW)
        return plan_pass(0, RAW_RECT_BYTES / (TILE * TILE * vnc.format.bytes));
    if (vnc.current.encoding != ENCODING_TIGHT) return plan_pass(0, UINT32_MAX);

    unsigned bytes = vnc.format.tpixel ? 3 : vnc.format.bytes;
    unsigned raw = DEFLATE_PIECE_MAX / (TILE * TILE * bytes);
    unsigned count = 0;
    if (vnc.jpeg)
        count += plan_pass(PHOTO, vnc.current.lastrect ? JPEG_MAX_TILES : raw);
    count += plan_pass(SOLID, vnc.current.lastrect ? UINT32_MAX : raw);
    count += plan_pass(0, vnc.current.lastrect ? DEFLATE_PIECE_MAX / (TILE * TILE) : raw);
    return count;
}

/* Copies: scrolls of the shadow, rect where the pixels go. */

static uint32_t *copy_source(const struct user_surface_scroll *c, unsigned x, unsigned y) {
    return shadow_row(x - (unsigned)c->dx, y - (unsigned)c->dy);
}

/* What a copy brings in each of count columns or rows from first: the pixels
 * that it alone makes the desktop's, less twice those it spoils. */
static void copy_scores(const struct user_surface_scroll *c, bool columns, unsigned first,
                        unsigned count, int *scores) {
    struct user_surface_rect r = c->rect;
    if (columns) {
        r.x += first;
        r.width = count;
    } else {
        r.y += first;
        r.height = count;
    }
    memset(scores, 0, count * sizeof(*scores));
    for (unsigned row = 0; row < r.height; ++row) {
        const uint32_t *d = desktop_row(r.x, r.y + row), *s = shadow_row(r.x, r.y + row);
        const uint32_t *copied = copy_source(c, r.x, r.y + row);
        for (unsigned x = 0; x < r.width; ++x) {
            int *score = &scores[columns ? x : row];
            if ((d[x] ^ copied[x]) & 0xffffffu) *score -= 2;
            else if ((d[x] ^ s[x]) & 0xffffffu) ++*score;
        }
    }
}

/* Drop an edge's worst non-positive run of columns or rows, looking past up
 * to PROBE of solid padding before a fixed header or edge UI. False when
 * nothing remains. */
static bool trim_edge(struct user_surface_scroll *c, bool columns, bool far) {
    enum { PROBE = 32 };
    struct user_surface_rect *r = &c->rect;
    unsigned lines = columns ? r->width : r->height, drop = 0, first = 0;
    int sum = 0, best = 0, scores[PROBE];
    for (unsigned n = 0; n < lines && n - drop < PROBE; ++n) {
        if (!(n % PROBE)) {
            unsigned count = lines - n < PROBE ? lines - n : PROBE;
            first = far ? lines - n - count : n;
            copy_scores(c, columns, first, count, scores);
        }
        sum += scores[(far ? lines - 1 - n : n) - first];
        if (sum <= best) {
            best = sum;
            drop = n + 1;
        }
    }
    if (columns) {
        r->width -= drop;
        if (!far) r->x += drop;
    } else {
        r->height -= drop;
        if (!far) r->y += drop;
    }
    return drop < lines;
}

/* Shrink a scroll's CopyRect away from stationary edges (such as a browser
 * side bar, fixed header/footer, or scrollbar) that already match the shadow
 * or that shifting would corrupt instead of matching the desktop. False when
 * nothing remains worth copying. */
static bool trim_copy(struct user_surface_scroll *c, bool exact) {
    struct user_surface_rect *r = &c->rect;
    for (; r->height && !rect_differs((struct tile){r->x, r->y, r->width, 1}); --r->height) ++r->y;
    if (!r->height) return false;
    while (!rect_differs((struct tile){r->x, r->y + r->height - 1, r->width, 1})) --r->height;
    unsigned left = r->width, right = 0;
    for (unsigned row = 0; row < r->height && (left || right < r->width); ++row) {
        const uint32_t *d = desktop_row(r->x, r->y + row), *s = shadow_row(r->x, r->y + row);
        unsigned x = 0;
        while (x < left && !((d[x] ^ s[x]) & 0xffffffu)) ++x;
        left = x;
        for (x = r->width; x > right && !((d[x - 1] ^ s[x - 1]) & 0xffffffu);) --x;
        right = x;
    }
    r->x += left;
    r->width = right - left;
    return !exact || (trim_edge(c, false, false) && trim_edge(c, false, true) &&
                      trim_edge(c, true, false) && trim_edge(c, true, true));
}

/* An update starts: the viewer's latest format and encodings, then the
 * queued scrolls, moved in the shadow as the viewer will move them. None
 * while a tile is forced: the viewer may hold nothing to move there. */
static void update_begin(void) {
    if (vnc.format_wanted) {
        vnc.format = vnc.wanted_format;
        vnc.format_wanted = false;
    }
    vnc.current = vnc.wanted;
    vnc.refreshing = vnc.refresh.width != 0;
    vnc.area = vnc.refreshing ? vnc.refresh : vnc.region;
    if (vnc.refreshing) {
        vnc.refresh.width = 0;
        vnc.more_messages |= vnc.viewer->net.in.count != 0;
    }
    /* A scroll can cross the subscription boundary. Compare the visible
     * pixels in that case instead of moving pixels outside the viewer's area. */
    if (vnc.refreshing || !whole_screen(vnc.area)) vnc.current.copyrect = false;
    vnc.jpeg = vnc.current.encoding == ENCODING_TIGHT && vnc.current.quality >= 0 &&
               vnc.format.tpixel;
    if (vnc.jpeg) jpeg_quality_set(&vnc.jpeg_quality, jpeg_qualities[vnc.current.quality]);
    if (vnc.current.encoding == ENCODING_TIGHT || vnc.current.encoding == ENCODING_ZRLE) {
        if (vnc.deflate_owner && vnc.deflate_owner != vnc.current.encoding) {
            /* Each piece ends on a byte boundary. Discard the match history
             * when reusing the buffer, but resume ZRLE without a new header. */
            if (vnc.deflate_owner == ENCODING_ZRLE) vnc.zrle_started = vnc.deflate.started;
            deflate_init(&vnc.deflate, vnc.deflate.buffer);
            if (vnc.current.encoding == ENCODING_TIGHT) vnc.tight_reset = true;
            else vnc.deflate.started = vnc.zrle_started;
        }
        vnc.deflate_owner = vnc.current.encoding;
    }
    /* Moves the shadow has had and the viewer no longer takes: all of the
     * screen, then. */
    if (!vnc.current.copyrect && vnc.copy_count) {
        vnc.copy_count = 0;
        vnc_mark(0, 0, vnc.width, vnc.height, FORCED);
    }
    bool forced = !vnc.current.copyrect;
    for (unsigned i = 0; i < vnc.tiles && !forced; ++i) forced = vnc.dirty[i] == FORCED;
    for (unsigned i = 0; i < vnc.scroll_count && !forced; ++i) {
        struct user_surface_scroll c = vnc.scrolls[i];
        struct user_surface_rect from;
        pixel_scroll_boxes(&vnc.scrolls[i], &from, &c.rect);
        if (!trim_copy(&c, i + 1 == vnc.scroll_count)) continue;
        vnc.copies[vnc.copy_count++] = c;
        for (unsigned n = 0; n < c.rect.height; ++n) {
            unsigned y = c.rect.y + (c.dy > 0 ? c.rect.height - 1 - n : n);
            memmove(shadow_row(c.rect.x, y), copy_source(&c, c.rect.x, y),
                    (size_t)c.rect.width * 4);
        }
    }
    vnc.scroll_count = 0;
    /* A one-off refresh can leave changes in the subscribed area to send. */
    vnc.damaged = vnc.refreshing;
    vnc.at = vnc.sub_x = vnc.sub_y = 0;
    vnc.stage = SCAN;
}

/* Compare in batches. Leave the shadow untouched until the scan commits,
 * so a scroll arriving during comparison can still restart it. */
static void scan_tiles(unsigned budget) {
    for (; vnc.at < vnc.tiles && budget; ++vnc.at) {
        unsigned i = vnc.at;
        uint8_t level = vnc.refreshing ? FORCED : vnc.dirty[i];
        if (!level) continue;
        struct tile t = tile_box(i % vnc.columns, i / vnc.columns, 1, 1);
        if (!t.width) continue;
        /* A one-off refresh must not consume damage on the other
         * side of its boundary in the same tile. */
        if (!vnc.refreshing || (t.width == TILE && t.height == TILE) || whole_screen(vnc.area))
            vnc.dirty[i] = CLEAN;
        if (level == FORCED) vnc.sending[i] = FORCED;
        else if (!vnc.sending[i]) {
            --budget;
            if (rect_differs(t)) vnc.sending[i] = DIRTY;
        }
    }
}

/* A video can have flat colours, subtitles and unchanged tiles between
 * moving parts. A separate JPEG per island costs a header each, often
 * with many lossless patches in between. Sample the changed tiles in a
 * repeating rectangle. Only group it when a substantial area has changed
 * and looks photographic. Bridge gaps inside the changes, but leave
 * stationary margins (e.g. text next to a video) in the viewer untouched. */
static void motion_photo(void) {
    struct tile t = vnc.picture;
    unsigned area = t.width * t.height;
    if (!vnc.jpeg || !vnc.moving || vnc.copy_count || vnc.refreshing ||
        !whole_screen(vnc.area) || vnc.now - vnc.picture_at >= MOTION_GAP_US ||
        t.width > RUN_TILES_MAX || area < LARGE_PHOTO_MIN_TILES)
        return;
    unsigned changed = 0, samples = 0, photos = 0, next = 0;
    unsigned stride = (area + MOTION_SAMPLES - 1) / MOTION_SAMPLES;
    unsigned left = vnc.columns, top = vnc.rows, right = 0, bottom = 0;
    for (unsigned r = t.y; r < t.y + t.height; ++r)
        for (unsigned c = t.x; c < t.x + t.width; ++c) {
            uint8_t level = vnc.sending[r * vnc.columns + c];
            if (level == FORCED) return;
            if (!level) continue;
            if (left > c) left = c;
            if (top > r) top = r;
            if (right <= c) right = c + 1;
            bottom = r + 1;
            if (changed++ != next) continue;
            next += stride;
            ++samples;
            if (classify_tile(tile_box(c, r, 1, 1), level, true) & PHOTO) ++photos;
        }
    if (changed * 4 < area || photos * 3 < samples) return;
    for (unsigned r = top; r < bottom; ++r)
        memset(vnc.sending + r * vnc.columns + left, DIRTY | PHOTO, right - left);
    vnc.photo = (struct tile){left, top, right - left, bottom - top};
}

/* The compositor and this capture run on CPU 0. Include damage behind
 * the scan cursor, then copy horizontal runs without yielding. Otherwise
 * even a tile found unchanged early in the scan can leave a stale patch
 * in a moving image. No second framebuffer is needed. */
static void capture(void) {
    if (vnc.damaged && !vnc.refreshing) {
        vnc.at = 0;
        vnc.damaged = false;
        scan_tiles(vnc.tiles);
    }
    for (unsigned r = 0; r < vnc.rows; ++r) {
        const uint8_t *line = vnc.sending + r * vnc.columns;
        for (unsigned c = 0; c < vnc.columns;) {
            if (!line[c]) {
                ++c;
                continue;
            }
            unsigned start = c;
            while (c < vnc.columns && line[c]) ++c;
            struct tile t = tile_box(start, r, c - start, 1);
            for (unsigned y = t.y; y < t.y + t.height; ++y)
                memcpy(shadow_row(t.x, y), desktop_row(t.x, y), (size_t)t.width * 4);
        }
    }
    vnc.at = 0;
    vnc.photo.width = 0;
    motion_photo();
    vnc.stage = CLASSIFY;
}

/* Capture reserved room for a worst-case rectangle. The optional JPEG
 * already fits, so the rectangle count is now final even without LastRect. */
static void send_begin(struct tile photo, const uint8_t *data, size_t length) {
    unsigned rectangles = vnc.copy_count + (length != 0) + plan();
    if (!rectangles) { /* nothing differed: the request waits on */
        vnc.stage = IDLE;
        vnc.requested_again = false;
        return;
    }
    uint8_t *out = vnc.send + vnc.send_length;
    *out++ = 0; /* FramebufferUpdate */
    *out++ = 0;
    out = put_be16(out, vnc.current.lastrect ? 0xffffu : rectangles);
    for (unsigned i = 0; i < vnc.copy_count; ++i) {
        const struct user_surface_scroll *c = &vnc.copies[i];
        const struct user_surface_rect *r = &c->rect;
        out = put_rect(out, r->x, r->y, r->width, r->height, ENCODING_COPYRECT);
        out = put_be16(put_be16(out, r->x - (unsigned)c->dx), r->y - (unsigned)c->dy);
    }
    if (length) out = vnc_put_jpeg(out, photo, data, length);
    vnc.copy_count = 0;
    vnc.send_length = (unsigned)(out - vnc.send);
    vnc.stage = SEND;
    vnc.at = vnc.sub_x = vnc.sub_y = 0;
}

/* Borrow the next deflate input until the JPEG is complete. The send
 * buffer itself may move as TCP drains between bands. Before planning,
 * a partial JPEG can go out on its own: if the first 32 KiB suggest the
 * image won't fit, send those rows now and plan only what remains. */
static bool jpeg_step(struct tile *photo, bool planning, uint8_t *data, size_t *length) {
    struct jpeg_progress p = vnc.jpeg_progress;
    unsigned columns = (photo->width + TILE - 1) / TILE;
    *length = jpeg_encode_bands(&p, STEP_TILES / columns, &vnc.jpeg_quality,
                                shadow_row(photo->x, photo->y), vnc.width,
                                photo->width, photo->height, data, DEFLATE_PIECE_MAX);
    if (*length && p.row < photo->height) {
        vnc.jpeg_progress = p;
        if (!planning || *length < DEFLATE_PIECE_MAX / 4 ||
            *length * photo->height <= DEFLATE_PIECE_MAX * p.row)
            return false;
        *length = 0;
    }
    if (!*length && planning && vnc.jpeg_progress.row) {
        photo->height = vnc.jpeg_progress.row;
        *length = jpeg_finish_bands(&vnc.jpeg_progress, &vnc.jpeg_quality, photo->width, data);
    }
    vnc.jpeg_progress = (struct jpeg_progress){0};
    return true;
}

static void photo_step(void) {
    struct tile t = vnc.photo;
    struct tile photo = tile_box(t.x, t.y, t.width, t.height);
    uint8_t *data = deflate_input(&vnc.deflate, DEFLATE_PIECE_MAX);
    size_t length;
    if (!jpeg_step(&photo, true, data, &length)) return;
    if (length) {
        /* Keep text and fine detail as lossless patches on top. A clipped
         * top edge can leave the prefix ending partway through a tile.
         * Leave that tile for the planner too. */
        unsigned bottom = (photo.y + photo.height) / TILE;
        if (photo.y + photo.height == vnc.area.y + vnc.area.height) bottom = t.y + t.height;
        for (unsigned y = t.y; y < bottom; ++y)
            for (unsigned x = t.x; x < t.x + t.width; ++x) {
                uint8_t *flags = &vnc.sending[y * vnc.columns + x];
                if (*flags & (PHOTO | SOLID)) *flags = CLEAN;
            }
    }
    send_begin(photo, data, length);
}

static void classify_step(void) {
    if (vnc.current.encoding == ENCODING_TIGHT) {
        for (unsigned n = 0; vnc.at < vnc.tiles && n < STEP_TILES; ++vnc.at) {
            unsigned i = vnc.at;
            if (!vnc.sending[i] || (vnc.sending[i] & PHOTO)) continue;
            struct tile t = tile_box(i % vnc.columns, i / vnc.columns, 1, 1);
            vnc.sending[i] = classify_tile(t, vnc.sending[i], vnc.jpeg);
            ++n;
        }
        if (vnc.at < vnc.tiles) return;
    }
    if (vnc.jpeg) {
        if (vnc.photo.width) {
            vnc.stage = ENCODE_PHOTO;
            return;
        }
        bridge_photos();
        if (!vnc.copy_count) {
            vnc.photo = large_photo();
            if (vnc.photo.width) {
                vnc.stage = ENCODE_PHOTO;
                return;
            }
        }
    }
    send_begin((struct tile){0}, NULL, 0);
}

bool vnc_update_step(void) {
    if (vnc.stage == IDLE) {
        if (vnc.fence == WAIT_NEXT || vnc.fence == FLUSH_FENCE) return false;
        if (vnc.fence == SEND_FENCE) {
            if (!room()) return false;
            uint8_t *out = vnc.send + vnc.send_length;
            *out++ = 248; /* ServerFence */
            *out++ = 0;
            *out++ = 0;
            *out++ = 0;
            out = put_be32(out, vnc.fence_flags);
            *out++ = vnc.fence_len;
            if (vnc.fence_len) {
                memcpy(out, vnc.fence_payload, vnc.fence_len);
                out += vnc.fence_len;
            }
            vnc.send_length = (unsigned)(out - vnc.send);
            if (vnc.fence_flags & FENCE_BLOCK_AFTER) vnc.fence = FLUSH_FENCE;
            else {
                vnc.fence = NO_FENCE;
                vnc.more_messages |= vnc.viewer->net.in.count != 0;
            }
            return true;
        }
        if (vnc.send_eocu) {
            if (!room()) return false;
            vnc.send[vnc.send_length++] = 150; /* EndOfContinuousUpdates */
            vnc.send_eocu = false;
            vnc.more_messages |= vnc.viewer->net.in.count != 0;
            return true;
        }
        if (!(vnc.requested || vnc.continuous) || !vnc.damaged) return false;
        update_begin();
    }
    if (vnc.stage == SCAN) {
        scan_tiles(STEP_TILES);
        if (vnc.at < vnc.tiles) return true;
        if (!room()) return false;
        capture();
        return true;
    }
    if (vnc.stage == CLASSIFY) {
        classify_step();
        return true;
    }
    if (vnc.stage == ENCODE_PHOTO) {
        photo_step();
        return true;
    }
    while (vnc.at < vnc.tiles && !vnc.boxes[vnc.at].width) ++vnc.at;
    if (vnc.at == vnc.tiles) {
        if (vnc.current.lastrect) {
            if (!room()) return false;
            uint8_t *out = put_rect(vnc.send + vnc.send_length, 0, 0, 0, 0,
                                    (uint32_t)ENCODING_LASTRECT);
            vnc.send_length = (unsigned)(out - vnc.send);
        }
        vnc.stage = IDLE;
        vnc.requested = vnc.requested_again;
        vnc.requested_again = false;
        return true;
    }
    unsigned c0 = vnc.at % vnc.columns, r0 = vnc.at / vnc.columns;
    unsigned w = vnc.boxes[vnc.at].width, h = vnc.boxes[vnc.at].height;
    int enc = vnc.current.encoding;

    if (enc != ENCODING_HEXTILE) {
        if (!room()) return false;
        struct tile box = tile_box(c0, r0, w, h);
        if (enc == ENCODING_ZRLE) vnc_send_zrle(box);
        else if (enc == ENCODING_RAW) vnc_send_raw(box);
        else {
            uint8_t flags = vnc.sending[vnc.at];
            size_t length = 0;
            uint8_t *data = NULL;
            if (!vnc.sub_y && (flags & USE_JPEG)) {
                data = deflate_input(&vnc.deflate, DEFLATE_PIECE_MAX);
                if (!jpeg_step(&box, false, data, &length)) return true;
            }
            if (length) {
                uint8_t *out = vnc_put_jpeg(vnc.send + vnc.send_length, box, data, length);
                vnc.send_length = (unsigned)(out - vnc.send);
            } else if (vnc.sub_y || !vnc_send_tight(box, flags & SOLID)) {
                /* With LastRect an oversized block can go one strip at a time. */
                (void)vnc_send_tight(tile_box(c0, r0 + vnc.sub_y, w, 1), false);
                clear_box(c0, r0 + vnc.sub_y, w, 1);
                if (++vnc.sub_y == h) {
                    vnc.sub_y = 0;
                    ++vnc.at;
                }
                return true;
            }
        }
        clear_box(c0, r0, w, h);
        ++vnc.at;
        return true;
    }

    /* ENCODING_HEXTILE: stream tiles of the 2D rectangle up to STEP_TILES per step. */
    unsigned sent = 0;
    while (sent < STEP_TILES) {
        if (!room()) return sent != 0;
        uint8_t *out = vnc.send + vnc.send_length;
        if (!vnc.sub_x && !vnc.sub_y) {
            struct tile r = tile_box(c0, r0, w, h);
            out = put_rect(out, r.x, r.y, r.width, r.height, ENCODING_HEXTILE);
        }
        struct tile t = tile_box(c0 + vnc.sub_x, r0 + vnc.sub_y, 1, 1);
        out = vnc_hextile(out, t);
        vnc.send_length = (unsigned)(out - vnc.send);
        vnc.sending[(r0 + vnc.sub_y) * vnc.columns + c0 + vnc.sub_x] = CLEAN;
        ++sent;
        if (++vnc.sub_x == w) {
            vnc.sub_x = 0;
            if (++vnc.sub_y == h) {
                vnc.sub_y = 0;
                ++vnc.at;
                break;
            }
        }
    }
    return true;
}
