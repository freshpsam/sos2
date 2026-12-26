/* Scales the desktop, drawn as XRGB8888 (sdk/graphics), to the screen: an
 * upright one is XRGB8888 too (QEMU's and a PC's), a turned one of any
 * supported format (the phones' and the tablet's). */
#include "graphics.h"
#include "platform.h"
#include "user_abi.h"

/* The largest scanout: QEMU's display, its window's own pixels where they fit
 * here, else the desktop itself up to USER_SURFACE_WIDTH_MAX wide
 * (boards/qemu/gpu.c); the Nexus 5's 1080x1920 panel on
 * ARM32 (the Redmi 2's is 720x1280), on AArch64 the Galaxy Tab A7 Lite's
 * 800x1340; and on a PC the desktop's part of its monitor
 * (boards/pc/kernel_board.c), up to an 8K monitor's. */
#ifdef __aarch64__
enum { SCANOUT_WIDTH = 1920, SCANOUT_HEIGHT = 1340 };
#elif defined(SOS2_BOARD_PC)
enum { SCANOUT_WIDTH = 7680, SCANOUT_HEIGHT = 4320 };
#else
enum { SCANOUT_WIDTH = 1920, SCANOUT_HEIGHT = 1920 };
#endif
_Static_assert(SCANOUT_WIDTH >= USER_SURFACE_WIDTH_MAX, "QEMU's display is the desktop");

bool gfx_scanout_fits(uint32_t width, uint32_t height) {
    return width <= SCANOUT_WIDTH && height <= SCANOUT_HEIGHT;
}

/* Words that may alias the scanout's bytes and a row's pixels. */
typedef uint32_t scan_word __attribute__((__may_alias__));
typedef uint16_t scan_half __attribute__((__may_alias__));

/* Four RGB888 pixels as three aligned words. */
static inline void pack_rgb888(scan_word *to, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    to[0] = (a & 0xffffff) | b << 24;
    to[1] = (b >> 8 & 0xffff) | c << 16;
    to[2] = (c >> 16 & 0xff) | d << 8;
}

/* One scanout row's pixels, built once from the source row it samples, then
 * stored to every scanout row that samples the same row: 2.4 of them on the
 * Nexus 5, 1.7 on the tablet. In the scanout's byte layout and at its word
 * phase, in cached CPU-private memory: building rows pixel by pixel in the
 * uncached scanout itself cost the Nexus 5 47 ms a full frame. */
static scan_word scaled_row[SCANOUT_WIDTH + 2] CPU_PRIVATE;

/* The source column each scanout column shows. */
static unsigned columns[SCANOUT_WIDTH] CPU_PRIVATE;

/* A turned scanout's rows are the source's columns (present_turned): TURN_TILE
 * of them are read together, a row's sixteen neighbouring pixels at a time, a
 * cache line, rather than a column at a time, each pixel of which lies in a
 * cache line of its own. A full redraw took the Nexus 5 5.6 ms so, 6.4 with
 * eight and 9.1 with four. turn_rows holds where the source row each scanout
 * column shows starts. */
enum { TURN_TILE = 16 };
static uint32_t turn_tile[TURN_TILE][SCANOUT_WIDTH] CPU_PRIVATE;
static size_t turn_rows[SCANOUT_WIDTH] CPU_PRIVATE;

/* n bytes from the row to the scanout, both at one word phase: aligned words
 * eight at a time, which the write buffer merges, and bytes at the ends. */
static void store_row(unsigned char *dst, const unsigned char *src, size_t n) {
    while (n && ((uintptr_t)dst & 3)) {
        *dst++ = *src++;
        --n;
    }
    scan_word *d = (scan_word *)dst;
    const scan_word *s = (const scan_word *)src;
#ifdef __arm__
    for (; n >= 32; n -= 32)
        __asm__ volatile("ldmia %1!, {r2, r3, r4, r5, r6, r7, r8, r9}\n\t"
                         "stmia %0!, {r2, r3, r4, r5, r6, r7, r8, r9}"
                         : "+r"(d), "+r"(s)
                         :
                         : "r2", "r3", "r4", "r5", "r6", "r7", "r8", "r9", "memory");
#else
    for (; n >= 32; n -= 32, d += 8, s += 8) {
        scan_word a = s[0], b = s[1], c = s[2], e = s[3], f = s[4], g = s[5], h = s[6], i = s[7];
        d[0] = a;
        d[1] = b;
        d[2] = c;
        d[3] = e;
        d[4] = f;
        d[5] = g;
        d[6] = h;
        d[7] = i;
    }
#endif
    for (; n >= 4; n -= 4) *d++ = *s++;
    dst = (unsigned char *)d;
    src = (const unsigned char *)s;
    while (n--) *dst++ = *src++;
}

/* count gathered pixels to a row in the scanout's format, at its word phase. */
static void pack_row(unsigned char *line, const uint32_t *from, unsigned count, unsigned bytes,
                     uint32_t alpha) {
    if (bytes == 4) {
        scan_word *to = (scan_word *)line;
        for (unsigned i = 0; i < count; ++i) to[i] = from[i] | alpha;
    } else if (bytes == 2) {
        scan_half *to = (scan_half *)line;
        for (unsigned i = 0; i < count; ++i) to[i] = rgb565(from[i]);
    } else {
        unsigned i = 0;
        for (; i < count && ((uintptr_t)line & 3); ++i, line += 3) put_rgb888(line, from[i]);
        scan_word *to = (scan_word *)line;
        for (; i + 4 <= count; i += 4, to += 3)
            pack_rgb888(to, from[i], from[i + 1], from[i + 2], from[i + 3]);
        line = (unsigned char *)to;
        for (; i < count; ++i, line += 3) put_rgb888(line, from[i]);
    }
}

/* Source row i's pixels of the tile, byte by byte at their 24-bit places. */
static void gather_rgb888(const uint32_t *src, uint32_t tile, unsigned n, unsigned i,
                          unsigned phase) {
    const uint32_t *p = src + turn_rows[i] + tile;
    for (unsigned k = 0; k < n; ++k)
        put_rgb888((unsigned char *)turn_tile[k] + phase + 3 * i, p[k]);
}

/* A tile of n source columns gathered straight into scanout rows, each
 * turn_tile row packed in the scanout's format from byte phase on: 32-bit
 * pixels at phase 0, 24-bit ones at any phase, four to three words once
 * aligned, which takes phase pixels. Count pixels each, from the source rows
 * turn_rows lists. */
static void gather_packed(const uint32_t *src, uint32_t tile, unsigned n, unsigned count,
                          unsigned bytes, unsigned phase, uint32_t alpha) {
    if (bytes == 4) {
        for (unsigned i = 0; i < count; ++i) {
            const uint32_t *p = src + turn_rows[i] + tile;
            for (unsigned k = 0; k < n; ++k) turn_tile[k][i] = p[k] | alpha;
        }
        return;
    }
    unsigned i = 0;
    for (; i < count && i < phase; ++i) gather_rgb888(src, tile, n, i, phase);
    for (; i + 4 <= count; i += 4) {
        const uint32_t *p0 = src + turn_rows[i] + tile, *p1 = src + turn_rows[i + 1] + tile,
                       *p2 = src + turn_rows[i + 2] + tile, *p3 = src + turn_rows[i + 3] + tile;
        size_t at = (phase + 3 * i) / 4;
        for (unsigned k = 0; k < n; ++k)
            pack_rgb888((scan_word *)turn_tile[k] + at, p0[k], p1[k], p2[k], p3[k]);
    }
    for (; i < count; ++i) gather_rgb888(src, tile, n, i, phase);
}

/* The scaler for a turned scanout, its region clipped: as drawn, a picture
 * dw by dh (the scanout's rows' count by their width) samples the source as
 * the unturned scaler does, and drawn (x, y) is stored in row x at column
 * dh - 1 - y. So each scanout row shows one source column, gathered a tile
 * of columns at a time, and is then stored to every row that shows it. Where
 * every row's pixels start at one word phase (rows whole words apart), as on
 * the Nexus 5 and the tablet, a 24- or 32-bit tile is gathered already packed;
 * otherwise each row is packed from the gathered pixels (pack_row), which
 * took the Nexus 5 9.0 ms a full redraw rather than 6.4 (eight columns a
 * tile). */
static void present_turned(struct framebuffer *visible, const struct framebuffer *source,
                           uint32_t start, uint32_t left, uint32_t top, uint32_t width,
                           uint32_t height) {
    const uint32_t dw = visible->height, dh = visible->width, sw = source->width,
                   sh = source->height;
    const size_t vs = visible->stride, ss = source->stride / 4;
    const unsigned bytes = bytes_per_pixel(visible->format);
    const uint32_t alpha = visible->format == PIXEL_ARGB8888 ? 0xff000000 : 0;
    const uint32_t *src = source->pixels;
    unsigned char *dst = visible->pixels;
    unsigned x0 = gfx_scaled_edge(left, dw, sw), x1 = gfx_scaled_edge(left + width, dw, sw);
    unsigned y0 = gfx_scaled_edge(top, dh, sh), y1 = gfx_scaled_edge(top + height, dh, sh);
    if (x0 >= x1 || y0 >= y1) return;
    /* Drawn rows y1 - 1 down to y0 are scanout columns c0 onward, showing
     * source rows (dh - 1 - c0 - i) * sh / dh. The divisions here, and each
     * scanout row's source column x * sw / dw below, are stepped: on ARM32 a
     * 64-bit division is a call to libgcc, which every row of every band
     * paid. */
    unsigned c0 = dh - y1, count = y1 - y0;
    {
        const uint32_t whole = sh / dh, part = sh % dh;
        uint64_t at = (uint64_t)(dh - 1 - c0) * sh;
        uint32_t row = (uint32_t)(at / dh), rest = (uint32_t)(at % dh);
        for (unsigned i = 0; i < count; ++i) {
            turn_rows[i] = (size_t)gfx_ring_row(row, start, sh) * ss;
            row -= whole;
            if (rest >= part) rest -= part;
            else {
                rest += dh - part;
                --row;
            }
        }
    }
    size_t row_bytes = (size_t)count * bytes;
    uint32_t last = (uint32_t)((uint64_t)(x1 - 1) * sw / dw);
    uint32_t built = UINT32_MAX, built_phase = 0, tile = 0, tiled = 0;
    const unsigned phase0 = (unsigned)(((uintptr_t)dst + (size_t)c0 * bytes) & 3);
    const bool packed = !(vs & 3) && ((bytes == 4 && !phase0) || bytes == 3);
    const uint32_t whole = sw / dw, part = sw % dw;
    uint64_t at = (uint64_t)x0 * sw;
    uint32_t column = (uint32_t)(at / dw), rest = (uint32_t)(at % dw);
    for (unsigned x = x0; x < x1; ++x) {
        /* The tile that holds the column: up to TURN_TILE columns from it,
         * gathered packed where every row starts at one word phase, else as
         * 32-bit pixels that pack_row packs per row. */
        if (column < tile || column >= tile + tiled) {
            tile = column;
            tiled = last - column + 1 < TURN_TILE ? last - column + 1 : TURN_TILE;
            if (packed) gather_packed(src, tile, tiled, count, bytes, phase0, alpha);
            else gather_packed(src, tile, tiled, count, 4, 0, 0);
        }
        unsigned char *out = dst + (size_t)x * vs + (size_t)c0 * bytes;
        if (packed)
            store_row(out, (const unsigned char *)turn_tile[column - tile] + phase0, row_bytes);
        else {
            unsigned phase = (unsigned)((uintptr_t)out & 3);
            if (column != built || phase != built_phase) {
                pack_row((unsigned char *)scaled_row + phase, turn_tile[column - tile], count,
                         bytes, alpha);
                built = column;
                built_phase = phase;
            }
            store_row(out, (const unsigned char *)scaled_row + phase, row_bytes);
        }
        column += whole;
        if ((rest += part) >= dw) {
            rest -= dw;
            ++column;
        }
    }
}

bool gfx_present_scaled(struct framebuffer *visible, const struct framebuffer *source,
                        uint32_t start, uint32_t left, uint32_t top, uint32_t width,
                        uint32_t height) {
    if (!gfx_framebuffer_valid(visible) || !gfx_framebuffer_valid(source) ||
        source->format != PIXEL_XRGB8888 || source->turned ||
        !gfx_scanout_fits(visible->width, visible->height) || start >= source->height)
        return false;
    uintptr_t a = (uintptr_t)visible->pixels, b = (uintptr_t)source->pixels;
    if (a < b + (size_t)source->stride * source->height &&
        b < a + (size_t)visible->stride * visible->height)
        return false;
    if (left >= source->width || top >= source->height || !width || !height) return true;
    if (width > source->width - left) width = source->width - left;
    if (height > source->height - top) height = source->height - top;
    if (visible->turned) {
        present_turned(visible, source, start, left, top, width, height);
        return true;
    }
    if (visible->format != PIXEL_XRGB8888) return false;
    const uint32_t vw = visible->width, vh = visible->height, sw = source->width,
                   sh = source->height;
    /* ceil(source_edge * destination_extent / source_extent) preserves the
     * full-frame sampling phase for non-integer scaling and clipped regions. */
    unsigned x0 = gfx_scaled_edge(left, vw, sw), x1 = gfx_scaled_edge(left + width, vw, sw);
    unsigned y0 = gfx_scaled_edge(top, vh, sh), y1 = gfx_scaled_edge(top + height, vh, sh);
    if (x0 >= x1 || y0 >= y1) return true;
    if (vw != sw)
        for (unsigned x = x0; x < x1; ++x) columns[x] = (uint64_t)x * sw / vw;
    uint32_t built = UINT32_MAX;
    for (unsigned y = y0; y < y1; ++y) {
        uint32_t sy = (uint32_t)((uint64_t)y * sh / vh);
        const uint32_t *row = (const uint32_t *)source->pixels +
                              (size_t)gfx_ring_row(sy, start, sh) * (source->stride / 4);
        const void *shown = row + x0;
        if (vw != sw) {
            if (sy != built)
                for (unsigned x = x0; x < x1; ++x) scaled_row[x - x0] = row[columns[x]];
            built = sy;
            shown = scaled_row;
        }
        store_row((unsigned char *)visible->pixels + (size_t)y * visible->stride + (size_t)x0 * 4,
                  shown, (size_t)(x1 - x0) * 4);
    }
    return true;
}
