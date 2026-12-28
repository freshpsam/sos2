#include "vnc.h"
#include <string.h>

static uint8_t *put_bytes(uint8_t *out, uint32_t value, unsigned count) {
    switch (count) {
        case 4: out[3] = (uint8_t)(value >> 24); __attribute__((fallthrough));
        case 3: out[2] = (uint8_t)(value >> 16); __attribute__((fallthrough));
        case 2: out[1] = (uint8_t)(value >> 8); __attribute__((fallthrough));
        default: out[0] = (uint8_t)value;
    }
    return out + count;
}

static uint32_t viewer_pixel(uint32_t rgb) {
    const struct format *f = &vnc.format;
    return f->channel[0][rgb >> 16 & 255] | f->channel[1][rgb >> 8 & 255] |
           f->channel[2][rgb & 255];
}

static uint8_t *put_pixel(uint8_t *out, uint32_t rgb) {
    return put_bytes(out, viewer_pixel(rgb), vnc.format.bytes);
}

static uint8_t *put_cpixel(uint8_t *out, uint32_t rgb) {
    return put_bytes(out, viewer_pixel(rgb) >> 8 * vnc.format.skip, vnc.format.cbytes);
}

/* The CPIXEL of the desktop's own format, and Tight's pixel of 24 bits. */
static uint8_t *put_bgr(uint8_t *out, uint32_t rgb) { return put_bytes(out, rgb, 3); }

static uint8_t *put_rgb(uint8_t *out, uint32_t rgb) {
    return put_bytes(out, __builtin_bswap32(rgb) >> 8, 3);
}

/* A tile's pixels, each written by put: inlined, for a loop without calls. */
static inline __attribute__((always_inline)) uint8_t *put_tile(uint8_t *out, struct tile t,
                                                               uint8_t *put(uint8_t *, uint32_t)) {
    for (unsigned row = 0; row < t.height; ++row) {
        const uint32_t *pixels = shadow_row(t.x, t.y + row);
        for (unsigned x = 0; x < t.width; ++x) out = put(out, pixels[x]);
    }
    return out;
}

void vnc_send_raw(struct tile r) {
    uint8_t *out = put_rect(vnc.send + vnc.send_length, r.x, r.y, r.width, r.height, ENCODING_RAW);
    if (!vnc.format.native) out = put_tile(out, r, put_pixel);
    else
        for (unsigned row = 0; row < r.height; ++row, out += (size_t)r.width * 4)
            memcpy(out, shadow_row(r.x, r.y + row), (size_t)r.width * 4);
    vnc.send_length = (unsigned)(out - vnc.send);
}

bool vnc_rect_is_solid(struct tile r, uint32_t *colour) {
    uint32_t first = *shadow_row(r.x, r.y) & 0xffffffu;
    for (unsigned row = 0; row < r.height; ++row) {
        const uint32_t *p = shadow_row(r.x, r.y + row);
        for (unsigned x = 0; x < r.width; ++x)
            if ((p[x] & 0xffffffu) != first) return false;
    }
    *colour = first;
    return true;
}

enum {
    HEXTILE_RAW = 1,
    HEXTILE_BACKGROUND = 2,
    HEXTILE_FOREGROUND = 4,
    HEXTILE_SUBRECTS = 8,
    HEXTILE_COLOURED = 16
};

/* A tile as Hextile: one colour; or a background (the tile's majority
 * colour, when it has one) under rectangles of a second colour or of any
 * colours, found greedily, wide then tall; or its pixels, once those
 * rectangles would take more. */
uint8_t *vnc_hextile(uint8_t *out, struct tile t) {
    uint32_t pixels[TILE * TILE], background = 0, first = *shadow_row(t.x, t.y) & 0xffffff,
                                  second = 0;
    unsigned count = 0, votes = 0;
    bool two = false, many = false;
    for (unsigned y = 0; y < t.height; ++y) {
        const uint32_t *row = shadow_row(t.x, t.y + y);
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
    unsigned raw = count * vnc.format.bytes, each = 2 + (many ? vnc.format.bytes : 0),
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
    return put_tile(out, t, put_pixel);
}

/* Tight's control byte, its palette filter, and its least data to deflate. */
enum {
    TIGHT_FILTER = 0x40,
    TIGHT_FILL = 0x80,
    TIGHT_JPEG = 0x90,
    TIGHT_PALETTE = 1,
    TIGHT_DEFLATED = 12
};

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
    return vnc.format.tpixel ? put_rgb(out, rgb) : put_pixel(out, rgb);
}

/* The rectangle's colours into palette (up to limit) and each pixel's index
 * into them at indices; limit + 1 when it has more. */
static unsigned palette_of(struct tile r, unsigned limit, uint32_t *palette, uint8_t *indices) {
    memset(vnc.slots, 0, sizeof(vnc.slots));
    unsigned count = 0, index = 0, mask = (1u << SLOT_BITS) - 1;
    uint32_t previous = UINT32_MAX;
    for (unsigned row = 0; row < r.height; ++row) {
        const uint32_t *pixels = shadow_row(r.x, r.y + row);
        for (unsigned x = 0; x < r.width; ++x) {
            uint32_t colour = pixels[x] & 0xffffffu;
            if (colour != previous) {
                unsigned slot = colour * 0x9e3779b1u >> (32 - SLOT_BITS);
                while (vnc.slots[slot] && palette[vnc.slots[slot] - 1] != colour)
                    slot = (slot + 1) & mask;
                if (!vnc.slots[slot]) {
                    if (count == limit) return limit + 1;
                    palette[count++] = colour;
                    vnc.slots[slot] = (uint16_t)count;
                }
                previous = colour;
                index = vnc.slots[slot] - 1;
            }
            *indices++ = (uint8_t)index;
        }
    }
    return count;
}

/* A tile's palette indices in bits each, from a byte's top, each row whole
 * bytes; out can be the indices themselves. Returns the end. */
static uint8_t *pack_bits(uint8_t *out, const uint8_t *indices, struct tile t, unsigned bits) {
    unsigned per_byte = 8 / bits;
    for (unsigned row = 0; row < t.height; ++row, indices += t.width)
        for (unsigned x = 0; x < t.width; x += per_byte) {
            unsigned byte = 0;
            for (unsigned i = 0; i < per_byte; ++i)
                byte = byte << bits | (x + i < t.width ? indices[x + i] : 0);
            *out++ = (uint8_t)byte;
        }
    return out;
}

/* Tight's data after its control, filter and palette: under TIGHT_DEFLATED
 * bytes as they are, else their length and the zlib stream's next piece,
 * which they were written at. */
static uint8_t *put_tight_data(uint8_t *out, uint8_t *ctrl, const uint8_t *data, size_t length) {
    if (length < TIGHT_DEFLATED) {
        memcpy(out, data, length);
        return out + length;
    }
    if (vnc.tight_reset) {
        *ctrl |= 0x01; /* reset stream 0 after a ZRLE interval */
        vnc.tight_reset = false;
    }
    return put_sized(out, deflate_piece(&vnc.deflate, length, out + COMPACT_MAX));
}

bool vnc_send_tight(struct tile r, bool check_solid) {
    uint8_t *base = vnc.send + vnc.send_length;
    uint8_t *out = put_rect(base, r.x, r.y, r.width, r.height, ENCODING_TIGHT);
    uint32_t colour;
    if (check_solid && vnc_rect_is_solid(r, &colour)) {
        *out++ = TIGHT_FILL;
        out = put_tight_pixel(out, colour);
        vnc.send_length = (unsigned)(out - vnc.send);
        return true;
    }
    size_t pixels_count = (size_t)r.width * r.height;
    unsigned px_bytes = vnc.format.tpixel ? 3 : vnc.format.bytes;
    if (pixels_count > DEFLATE_PIECE_MAX) return false;
    uint8_t *data = deflate_input(&vnc.deflate, pixels_count * px_bytes <= DEFLATE_PIECE_MAX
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
        size_t length =
            colours == 2 ? (size_t)(pack_bits(data, data, r, 1) - data) : pixels_count;
        out = put_tight_data(out, ctrl, data, length);
    } else {
        if (pixels_count * px_bytes > DEFLATE_PIECE_MAX) return false;
        uint8_t *ctrl = out;
        *out++ = 0; /* stream 0, the pixels as they are */
        uint8_t *end =
            vnc.format.tpixel ? put_tile(data, r, put_rgb) : put_tile(data, r, put_pixel);
        out = put_tight_data(out, ctrl, data, (size_t)(end - data));
    }
    vnc.send_length = (unsigned)(out - vnc.send);
    return true;
}

uint8_t *vnc_put_jpeg(uint8_t *out, struct tile photo, const uint8_t *data, size_t length) {
    out = put_rect(out, photo.x, photo.y, photo.width, photo.height, ENCODING_TIGHT);
    *out++ = TIGHT_JPEG;
    out = put_compact(out, length);
    memcpy(out, data, length);
    return out + length;
}

/* Encode one <= 64x64 ZRLE sub-tile (RFC 6143 7.7.6) into out, using scratch
 * (4096 bytes) for palette indices. Always emits at most 1 + w * h * cbytes. */
static uint8_t *zrle_tile(uint8_t *out, struct tile t, uint8_t *scratch) {
    unsigned cbytes = vnc.format.cbytes, total = t.width * t.height;
    unsigned raw_bytes = 1 + total * cbytes;
    uint32_t palette[127];
    unsigned colours = palette_of(t, 127, palette, scratch);
    if (colours == 1) {
        *out++ = 1; /* solid */
        return put_cpixel(out, palette[0]);
    }
    unsigned bits = colours == 2 ? 1 : colours <= 4 ? 2 : 4;
    if (colours <= 16 &&
        1 + colours * cbytes + t.height * ((t.width * bits + 7) / 8) <= raw_bytes) {
        *out++ = (uint8_t)colours;
        for (unsigned i = 0; i < colours; ++i) out = put_cpixel(out, palette[i]);
        return pack_bits(out, scratch, t, bits);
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
    return vnc.format.native ? put_tile(out, t, put_bgr) : put_tile(out, t, put_cpixel);
}

void vnc_send_zrle(struct tile r) {
    uint8_t *out = put_rect(vnc.send + vnc.send_length, r.x, r.y, r.width, r.height, ENCODING_ZRLE);
    unsigned zcols = (r.width + ZRLE_TILE - 1) / ZRLE_TILE;
    unsigned zrows = (r.height + ZRLE_TILE - 1) / ZRLE_TILE;
    size_t worst = (size_t)zcols * zrows * (1 + ZRLE_TILE * ZRLE_TILE * vnc.format.cbytes);
    uint8_t *data = deflate_input(&vnc.deflate, worst), *p = data;
    /* out + 4 has > 128 KiB free until deflate_piece writes there: reuse 4 KiB as scratch. */
    uint8_t *scratch = out + 4;
    for (unsigned ty = 0; ty < r.height; ty += ZRLE_TILE) {
        unsigned th = r.height - ty < ZRLE_TILE ? r.height - ty : ZRLE_TILE;
        for (unsigned tx = 0; tx < r.width; tx += ZRLE_TILE) {
            unsigned tw = r.width - tx < ZRLE_TILE ? r.width - tx : ZRLE_TILE;
            p = zrle_tile(p, (struct tile){r.x + tx, r.y + ty, tw, th}, scratch);
        }
    }
    size_t packed = deflate_piece(&vnc.deflate, (size_t)(p - data), out + 4);
    out = put_be32(out, (uint32_t)packed) + packed;
    vnc.send_length = (unsigned)(out - vnc.send);
}
