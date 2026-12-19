#include "kernel_graphics.h"
#include "user_abi.h"
#include <limits.h>
#if __STDC_HOSTED__
#include <pthread.h>
#endif
#include "font_outlines.h"

/* Hand-drawn 5 by 7 glyphs. Each row uses its five low bits, left to right. */
static const uint8_t letters[26][7] = {
    {14, 17, 17, 31, 17, 17, 17}, {30, 17, 17, 30, 17, 17, 30}, {14, 17, 16, 16, 16, 17, 14},
    {30, 17, 17, 17, 17, 17, 30}, {31, 16, 16, 30, 16, 16, 31}, {31, 16, 16, 30, 16, 16, 16},
    {14, 17, 16, 23, 17, 17, 15}, {17, 17, 17, 31, 17, 17, 17}, {14, 4, 4, 4, 4, 4, 14},
    {7, 2, 2, 2, 18, 18, 12},     {17, 18, 20, 24, 20, 18, 17}, {16, 16, 16, 16, 16, 16, 31},
    {17, 27, 21, 21, 17, 17, 17}, {17, 25, 25, 21, 19, 19, 17}, {14, 17, 17, 17, 17, 17, 14},
    {30, 17, 17, 30, 16, 16, 16}, {14, 17, 17, 17, 21, 18, 13}, {30, 17, 17, 30, 20, 18, 17},
    {15, 16, 16, 14, 1, 1, 30},   {31, 4, 4, 4, 4, 4, 4},       {17, 17, 17, 17, 17, 17, 14},
    {17, 17, 17, 17, 17, 10, 4},  {17, 17, 17, 21, 21, 21, 10}, {17, 17, 10, 4, 10, 17, 17},
    {17, 17, 10, 4, 4, 4, 4},     {31, 1, 2, 4, 8, 16, 31}};
/* Preserve text casing, including the lowercase sos2 name. */
static const uint8_t lowercase[26][7] = {
    {0, 0, 14, 1, 15, 17, 15},  {16, 16, 30, 17, 17, 17, 30}, {0, 0, 14, 16, 16, 17, 14},
    {1, 1, 15, 17, 17, 17, 15}, {0, 0, 14, 17, 31, 16, 14},   {6, 9, 8, 28, 8, 8, 8},
    {0, 0, 15, 17, 15, 1, 14},  {16, 16, 30, 17, 17, 17, 17}, {4, 0, 12, 4, 4, 4, 14},
    {2, 0, 6, 2, 2, 18, 12},    {16, 16, 18, 20, 24, 20, 18}, {12, 4, 4, 4, 4, 4, 14},
    {0, 0, 26, 21, 21, 21, 21}, {0, 0, 30, 17, 17, 17, 17},   {0, 0, 14, 17, 17, 17, 14},
    {0, 0, 30, 17, 30, 16, 16}, {0, 0, 15, 17, 15, 1, 1},     {0, 0, 22, 25, 16, 16, 16},
    {0, 0, 15, 16, 14, 1, 30},  {8, 8, 28, 8, 8, 9, 6},       {0, 0, 17, 17, 17, 19, 13},
    {0, 0, 17, 17, 17, 10, 4},  {0, 0, 17, 17, 21, 21, 10},   {0, 0, 17, 10, 4, 10, 17},
    {0, 0, 17, 17, 15, 1, 14},  {0, 0, 31, 2, 4, 8, 31}};
static const uint8_t digits[10][7] = {{14, 17, 19, 21, 25, 17, 14}, {4, 12, 4, 4, 4, 4, 14},
                                      {14, 17, 1, 2, 4, 8, 31},     {30, 1, 1, 14, 1, 1, 30},
                                      {2, 6, 10, 18, 31, 2, 2},     {31, 16, 16, 30, 1, 1, 30},
                                      {14, 16, 16, 30, 17, 17, 14}, {31, 1, 2, 4, 8, 8, 8},
                                      {14, 17, 17, 14, 17, 17, 14}, {14, 17, 17, 15, 1, 1, 14}};

static unsigned bytes_per_pixel(enum pixel_format format) {
    switch (format) {
        case PIXEL_RGB565: return 2;
        case PIXEL_RGB888: return 3;
        case PIXEL_XRGB8888:
        case PIXEL_ARGB8888: return 4;
        default: return 0;
    }
}

/* A colour as an RGB565 pixel, and stored as an RGB888 one's three bytes. */
static inline uint16_t rgb565(uint32_t color) {
    return (uint16_t)(((color >> 8) & 0xf800) | ((color >> 5) & 0x7e0) | ((color >> 3) & 0x1f));
}

static inline void put_rgb888(unsigned char *p, uint32_t color) {
    p[0] = (uint8_t)color;
    p[1] = (uint8_t)(color >> 8);
    p[2] = (uint8_t)(color >> 16);
}

bool gfx_framebuffer_valid(const struct framebuffer *fb) {
    if (!fb || !fb->pixels || !fb->width || !fb->height) return false;
    unsigned bytes = bytes_per_pixel(fb->format);
    return bytes && (bytes == 3 || (!(fb->stride % bytes) && !((uintptr_t)fb->pixels % bytes))) &&
           fb->stride / bytes >= fb->width && (uint64_t)fb->stride * fb->height <= SIZE_MAX &&
           (uint64_t)fb->stride * fb->height <= UINTPTR_MAX - (uintptr_t)fb->pixels;
}

/* Drawing coordinates to pixels (struct framebuffer's columns and rows): the
 * first pixel at or past the coordinate whose nearest is at or past it, as
 * the kernel's scaler samples (gfx_scaled_edge), so that what is drawn at the
 * screen's own pixels lies where the desktop's pixels, scaled, would. */
static int64_t to_pixels(int64_t v, uint32_t pixels, uint32_t units) {
    if (!units || units == pixels) return v;
    if (v >= 0) return (int64_t)(((uint64_t)v * pixels + units - 1) / units);
    return -(int64_t)(((uint64_t)-v * pixels) / units);
}

static int64_t pixel_x(const struct framebuffer *fb, int64_t x) {
    return to_pixels(x, gfx_width(fb), fb->columns);
}

static int64_t pixel_y(const struct framebuffer *fb, int64_t y) {
    return to_pixels(y, gfx_height(fb), fb->rows);
}

/* Fills the drawn pixels [left, right) by [top, bottom) that the framebuffer has. */
static void fill(struct framebuffer *fb, int64_t left, int64_t top, int64_t right,
                 int64_t bottom, uint32_t color) {
    if (left < 0) left = 0;
    if (top < 0) top = 0;
    if (right > gfx_width(fb)) right = gfx_width(fb);
    if (bottom > gfx_height(fb)) bottom = gfx_height(fb);
    if (right <= left || bottom <= top) return;
    if (fb->turned) {
        /* Drawn columns are stored rows; drawn rows run right to left. */
        int64_t drawn_left = left, drawn_right = right;
        left = fb->width - bottom;
        right = fb->width - top;
        top = drawn_left;
        bottom = drawn_right;
    }
    unsigned bytes = bytes_per_pixel(fb->format);
    color &= 0xffffff;
    if (fb->format == PIXEL_ARGB8888) color |= 0xff000000;
    uint16_t half = rgb565(color);
    size_t count = (size_t)(right - left);
    for (int64_t row = top; row < bottom; ++row) {
        uint8_t *line = (uint8_t *)fb->pixels + (size_t)row * fb->stride + (size_t)left * bytes;
        if (bytes == 4)
            for (uint32_t *p = (uint32_t *)line, *end = p + count; p < end; ++p) *p = color;
        else if (bytes == 2)
            for (uint16_t *p = (uint16_t *)line, *end = p + count; p < end; ++p) *p = half;
        else
            for (size_t i = 0; i < count; ++i) put_rgb888(line + 3 * i, color);
    }
}

void gfx_rect(struct framebuffer *fb, int x, int y, int w, int h, uint32_t color) {
    if (!gfx_framebuffer_valid(fb) || w <= 0 || h <= 0) return;
    int64_t left = x < 0 ? 0 : x;
    int64_t top = y < 0 ? 0 : y;
    int64_t right = (int64_t)x + w;
    int64_t bottom = (int64_t)y + h;
    if (right > gfx_columns(fb)) right = gfx_columns(fb);
    if (bottom > gfx_rows(fb)) bottom = gfx_rows(fb);
    if (right <= left || bottom <= top) return;
    fill(fb, pixel_x(fb, left), pixel_y(fb, top), pixel_x(fb, right), pixel_y(fb, bottom), color);
}

void gfx_image(struct framebuffer *fb, int x, int y, int width, int height,
               const uint32_t *pixels) {
    if (!gfx_framebuffer_valid(fb) || !pixels || width <= 0 || height <= 0) return;
    /* Each image pixel fills the framebuffer's pixels it covers (fill clips
     * them), its columns' edges worked out once for every row. */
    enum { BAND = 64 };
    int64_t edges[BAND + 1];
    for (int first = 0; first < width; first += BAND) {
        int count = width - first < BAND ? width - first : BAND;
        for (int i = 0; i <= count; ++i) edges[i] = pixel_x(fb, (int64_t)x + first + i);
        for (int row = 0; row < height; ++row) {
            int64_t py = (int64_t)y + row;
            if (py < 0 || py >= gfx_rows(fb)) continue;
            int64_t top = pixel_y(fb, py), bottom = pixel_y(fb, py + 1);
            const uint32_t *line = pixels + (size_t)row * (size_t)width + (size_t)first;
            for (int i = 0; i < count; ++i)
                if (line[i] >> 31) fill(fb, edges[i], top, edges[i + 1], bottom, line[i]);
        }
    }
}

static uint8_t glyph_row(unsigned char c, unsigned row) {
    if (c >= 'a' && c <= 'z') return lowercase[c - 'a'][row];
    if (c >= 'A' && c <= 'Z') return letters[c - 'A'][row];
    if (c >= '0' && c <= '9') return digits[c - '0'][row];
    switch (c) {
        case ' ': return 0;
        case '-': return row == 3 ? 14 : 0;
        case '+': return row == 3 ? 31 : (row > 0 && row < 6 ? 4 : 0);
        case '=': return row == 2 || row == 4 ? 31 : 0;
        case '_': return row == 6 ? 31 : 0;
        case '*': {
            static const uint8_t g[] = {0, 4, 21, 14, 21, 4, 0};
            return g[row];
        }
        case '"': return row < 3 ? 10 : 0;
        case '`': return row == 0 ? 8 : row == 1 ? 4 : 0;
        case '~': {
            static const uint8_t g[] = {0, 0, 9, 22, 0, 0, 0};
            return g[row];
        }
        case '[': return row == 0 || row == 6 ? 14 : 8;
        case ']': return row == 0 || row == 6 ? 14 : 2;
        case '{': {
            static const uint8_t g[] = {2, 4, 4, 8, 4, 4, 2};
            return g[row];
        }
        case '}': {
            static const uint8_t g[] = {8, 4, 4, 2, 4, 4, 8};
            return g[row];
        }
        case '<': {
            static const uint8_t g[] = {0, 2, 4, 8, 4, 2, 0};
            return g[row];
        }
        case '>': {
            static const uint8_t g[] = {0, 8, 4, 2, 4, 8, 0};
            return g[row];
        }
        case '\\': return row < 5 ? (uint8_t)(16u >> row) : 0;
        case '.': return row == 6 ? 4 : 0;
        case ',': return row == 5 ? 4 : row == 6 ? 8 : 0;
        case ':': return row == 2 || row == 5 ? 4 : 0;
        case ';': return row == 2 || row == 5 ? 4 : row == 6 ? 8 : 0;
        case '!': return row < 5 || row == 6 ? 4 : 0;
        case '\'': return row < 2 ? 4 : row == 2 ? 8 : 0;
        case '(': return row == 0 || row == 6 ? 2 : row == 1 || row == 5 ? 4 : 8;
        case ')': return row == 0 || row == 6 ? 8 : row == 1 || row == 5 ? 4 : 2;
        case '|': return 4;
        case '^': return row == 0 ? 4 : row == 1 ? 10 : row == 2 ? 17 : 0;
        case '#': return row == 2 || row == 4 ? 31 : 10;
        case '$': {
            static const uint8_t g[] = {4, 15, 20, 14, 5, 30, 4};
            return g[row];
        }
        case '%': {
            static const uint8_t g[] = {25, 25, 2, 4, 8, 19, 19};
            return g[row];
        }
        case '&': {
            static const uint8_t g[] = {12, 18, 20, 8, 21, 18, 13};
            return g[row];
        }
        case '@': {
            static const uint8_t g[] = {14, 17, 23, 21, 23, 16, 14};
            return g[row];
        }
        case '/': return row < 5 ? (uint8_t)(1u << row) : 0;
        default: {
            static const uint8_t question[7] = {14, 17, 1, 2, 4, 0, 4};
            return question[row];
        }
    }
}

/* One character's 5x7 dots from (x, y), each scale square. */
static void dots(struct framebuffer *fb, int64_t x, int64_t y, unsigned char c, unsigned scale,
                 uint32_t color) {
    for (unsigned row = 0; row < 7; ++row) {
        uint8_t bits = glyph_row(c, row);
        for (unsigned col = 0; col < 5; ++col) {
            if (!(bits & (1u << (4u - col)))) continue;
            int64_t px = x + col * (int64_t)scale;
            int64_t py = y + row * (int64_t)scale;
            if (px >= INT_MIN && px <= INT_MAX && py >= INT_MIN && py <= INT_MAX)
                gfx_rect(fb, (int)px, (int)py, (int)scale, (int)scale, color);
        }
    }
}

/* The desktop's face: DejaVu Sans Mono (font_outlines.h) at ten of a scale's
 * units to the em, so that its characters are about the 6 units apart that
 * layouts measure (gfx_text_width) and its capitals 7.3 tall, standing on
 * the baseline 7 units below the line's top. A glyph is rendered once for
 * each size into a cache of 8-bit coverage: its outline flattened to edges,
 * sampled on SUBLINES lines a pixel row, each line's coverage exact across.
 * Units of fewer than SMOOTH_DOT/256 pixels (the small type of a desktop
 * shown 1:1) keep the 5x7 dots, whose whole pixels read better than an
 * outline seven pixels tall, as do units of more than DOT_MOST/256 (none
 * that the desktop draws). */
enum {
    EM_UNITS = 10,
    BASELINE_UNITS = 7,
    SMOOTH_DOT = 384,
    SUBLINES = 16,
    GLYPH_MOST = 256, /* a glyph's largest side, in pixels */
    /* The largest size, a unit's pixels times 256: a line of the face,
     * which holds every glyph (font_outlines.h), GLYPH_MOST pixels less one
     * each way for rounding. */
    DOT_MOST = (GLYPH_MOST - 2) * FONT_UNITS * 256 / (EM_UNITS * (FONT_ASCENT + FONT_DESCENT)),
    /* How far font_across moves a glyph left: its advance centred where a
     * 5x7 glyph's dots were, 2.5 units into its 6, as gfx_text_width centres
     * text. */
    ACROSS_SHIFT = FONT_ADVANCE / 2 - 5 * FONT_UNITS / (2 * EM_UNITS),
    EDGES_MOST = 2048,
    CROSSINGS_MOST = 64,
    CACHE_BYTES = 512 * 1024,
    CACHE_SLOTS = 1024 /* a power of two */
};
_Static_assert(FONT_UNITS == 2048, "font_scaled divides by shifting");
_Static_assert(CACHE_SLOTS == 1024, "glyph_at hashes to ten bits");

/* The kernel keeps these in CPU 0's cached memory; only CPU 0 draws. */
#if __STDC_HOSTED__
#define CPU_PRIVATE
#else
#define CPU_PRIVATE __attribute__((section(".cpu_private")))
#endif

struct cached_glyph {
    uint16_t dot; /* its size: a unit's pixels times 256 */
    uint8_t code, used;
    int16_t left, top; /* its bitmap's first column from the pen, row from the baseline */
    uint16_t width, height;
    uint32_t offset; /* its bitmap's in glyph_bytes */
};

struct edge {
    int32_t x0, y0, y1, dir; /* from (x0, y0) down to y1, in 1/256 pixels */
    int32_t slope;           /* x's change a 1/256 pixel down, in 1/65536 pixels */
};

static struct cached_glyph glyph_slots[CACHE_SLOTS] CPU_PRIVATE;
static uint8_t glyph_bytes[CACHE_BYTES] CPU_PRIVATE;
static uint32_t glyph_used CPU_PRIVATE;
static unsigned glyph_count CPU_PRIVATE;
static struct edge edges[EDGES_MOST] CPU_PRIVATE;
static unsigned edge_count CPU_PRIVATE;
static uint16_t coverage[GLYPH_MOST] CPU_PRIVATE;
static struct crossing {
    int32_t x, dir;
} crossings[CROSSINGS_MOST] CPU_PRIVATE;

/* The cache's users: in the kernel CPU 0 alone (a panic draws the dots), in
 * an app its threads, one at a time. */
#if __STDC_HOSTED__
static pthread_mutex_t cache_lock = PTHREAD_MUTEX_INITIALIZER;
static void cache_take(void) { pthread_mutex_lock(&cache_lock); }
static void cache_give(void) { pthread_mutex_unlock(&cache_lock); }
#else
static void cache_take(void) {}
static void cache_give(void) {}
#endif

/* A font coordinate in 1/256 pixels at dot/256 pixels a unit, rounded down. */
static int32_t font_scaled(int32_t v, unsigned dot) {
    return (int32_t)(((int64_t)v * dot * EM_UNITS) >> 11);
}

/* The same across, ACROSS_SHIFT to the left. */
static int32_t font_across(int32_t v, unsigned dot) { return font_scaled(v - ACROSS_SHIFT, dot); }

static void add_edge(int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    if (y0 == y1 || edge_count == EDGES_MOST) return;
    int32_t dir = 1;
    if (y0 > y1) {
        int32_t x = x0, y = y0;
        x0 = x1, y0 = y1, x1 = x, y1 = y;
        dir = -1;
    }
    edges[edge_count++] = (struct edge){
        x0, y0, y1, dir, (int32_t)(((int64_t)(x1 - x0) * 256) / (y1 - y0))};
}

/* A quadratic curve as lines, each within 1/16 pixel of it. */
static void add_curve(int32_t x0, int32_t y0, int32_t cx, int32_t cy, int32_t x1, int32_t y1) {
    int32_t ax = x0 - 2 * cx + x1, ay = y0 - 2 * cy + y1;
    uint32_t bend = (uint32_t)(ax < 0 ? -ax : ax) + (uint32_t)(ay < 0 ? -ay : ay);
    int32_t n = 1;
    while (n < 16 && (uint32_t)(n * n) * 128 < bend) ++n;
    int32_t px = x0, py = y0, nn = n * n;
    for (int32_t i = 1; i <= n; ++i) {
        int32_t a = (n - i) * (n - i), b = 2 * i * (n - i), c = i * i;
        int32_t qx = (x0 * a + cx * b + x1 * c) / nn, qy = (y0 * a + cy * b + y1 * c) / nn;
        add_edge(px, py, qx, qy);
        px = qx;
        py = qy;
    }
}

/* Coverage of what a sample line's crossings enclose from a to b. */
static void cover(int32_t a, int32_t b, unsigned width) {
    if (a < 0) a = 0;
    if (b > (int32_t)width * 256) b = (int32_t)width * 256;
    if (b <= a) return;
    unsigned first = (unsigned)a >> 8, last = (unsigned)b >> 8;
    if (first == last) {
        coverage[first] += (uint16_t)(b - a);
        return;
    }
    coverage[first] += (uint16_t)(256 - (a & 255));
    for (unsigned i = first + 1; i < last; ++i) coverage[i] += 256;
    if (last < width) coverage[last] += (uint16_t)(b & 255);
}

/* The glyph's coverage at dot into out, width by height from its bitmap's
 * corner, left and top pixels from the pen and the baseline. */
static void render(const struct font_glyph *g, unsigned dot, int left, int top, unsigned width,
                   unsigned height, uint8_t *out) {
    edge_count = 0;
    const int16_t *p = font_points + g->first;
    for (unsigned c = 0; c < g->contours; ++c) {
        unsigned n = (uint16_t)*p++;
        int32_t x0 = 0, y0 = 0, cx = 0, cy = 0;
        bool control = false;
        for (unsigned i = 0; i <= n; ++i) {
            /* The last turn closes the contour at its start, on the outline. */
            unsigned k = i < n ? i : 0;
            int32_t packed = p[2 * k];
            bool off = packed & 1;
            int32_t x = font_across((packed - (int32_t)off) / 2, dot) - left * 256,
                    y = -font_scaled(p[2 * k + 1], dot) - top * 256;
            if (off) {
                cx = x;
                cy = y;
                control = true;
                continue;
            }
            if (i && control) add_curve(x0, y0, cx, cy, x, y);
            else if (i) add_edge(x0, y0, x, y);
            control = false;
            x0 = x;
            y0 = y;
        }
        p += 2 * n;
    }
    for (unsigned row = 0; row < height; ++row) {
        for (unsigned i = 0; i < width; ++i) coverage[i] = 0;
        for (unsigned line = 0; line < SUBLINES; ++line) {
            int32_t at = (int32_t)(row * 256 + line * (256 / SUBLINES) + 256 / SUBLINES / 2);
            unsigned n = 0;
            for (unsigned e = 0; e < edge_count && n < CROSSINGS_MOST; ++e) {
                const struct edge *d = &edges[e];
                if (at < d->y0 || at >= d->y1) continue;
                int32_t x = d->x0 + (int32_t)(((int64_t)(at - d->y0) * d->slope) >> 8);
                unsigned j = n++;
                for (; j && crossings[j - 1].x > x; --j) crossings[j] = crossings[j - 1];
                crossings[j] = (struct crossing){x, d->dir};
            }
            int32_t winding = 0;
            for (unsigned j = 0; j < n; ++j) {
                if (winding) cover(crossings[j - 1].x, crossings[j].x, width);
                winding += crossings[j].dir;
            }
        }
        for (unsigned i = 0; i < width; ++i) {
            unsigned alpha = coverage[i] >> 4;
            out[row * width + i] = (uint8_t)(alpha > 255 ? 255 : alpha);
        }
    }
}

/* The cached glyph for c at dot, rendered now if it is not yet; NULL for one
 * too large to cache, which none is up to DOT_MOST. */
static const struct cached_glyph *glyph_at(unsigned char c, unsigned dot) {
    if (c < FONT_FIRST || c > FONT_LAST) c = '?';
    if (!dot || dot > UINT16_MAX) return 0;
    unsigned key = (unsigned)c | (unsigned)dot << 7, slot = (key * 2654435761u) >> 22;
    for (unsigned probe = 0; probe < CACHE_SLOTS; ++probe) {
        struct cached_glyph *e = &glyph_slots[(slot + probe) & (CACHE_SLOTS - 1)];
        if (e->used && e->code == c && e->dot == dot) return e;
        if (!e->used) break;
    }
    const struct font_glyph *g = &font_glyphs[c - FONT_FIRST];
    int32_t left = g->contours ? font_across(g->x0, dot) >> 8 : 0,
            right = g->contours ? (font_across(g->x1, dot) + 255) >> 8 : 0,
            top = g->contours ? (-font_scaled(g->y1, dot)) >> 8 : 0,
            bottom = g->contours ? (-font_scaled(g->y0, dot) + 255) >> 8 : 0;
    if (right - left > GLYPH_MOST || bottom - top > GLYPH_MOST) return 0;
    uint32_t bytes = (uint32_t)((right - left) * (bottom - top));
    if (glyph_used + bytes > CACHE_BYTES || glyph_count >= CACHE_SLOTS * 3 / 4) {
        /* Full: start over with the sizes in use. */
        for (unsigned i = 0; i < CACHE_SLOTS; ++i) glyph_slots[i].used = 0;
        glyph_used = 0;
        glyph_count = 0;
    }
    struct cached_glyph *e = &glyph_slots[slot];
    while (e->used) e = &glyph_slots[(unsigned)(e - glyph_slots + 1) & (CACHE_SLOTS - 1)];
    *e = (struct cached_glyph){(uint16_t)dot, c, 1, (int16_t)left, (int16_t)top,
                               (uint16_t)(right - left), (uint16_t)(bottom - top), glyph_used};
    render(g, dot, left, top, e->width, e->height, glyph_bytes + glyph_used);
    glyph_used += bytes;
    ++glyph_count;
    return e;
}

/* over at alpha/255 on under, both XRGB. */
static uint32_t mix(uint32_t under, uint32_t over, unsigned alpha) {
    unsigned a = alpha + (alpha >> 7), rest = 256 - a;
    uint32_t rb = ((under & 0xff00ff) * rest + (over & 0xff00ff) * a) >> 8;
    uint32_t g = ((under & 0x00ff00) * rest + (over & 0x00ff00) * a) >> 8;
    return (rb & 0xff00ff) | (g & 0x00ff00);
}

/* The drawn pixel (x, y), within the framebuffer, color at alpha over it. */
static void blend(struct framebuffer *fb, int64_t x, int64_t y, uint32_t color, unsigned alpha) {
    int64_t row = fb->turned ? x : y, column = fb->turned ? (int64_t)fb->width - 1 - y : x;
    uint8_t *p = (uint8_t *)fb->pixels + (size_t)row * fb->stride;
    if (fb->format == PIXEL_RGB565) {
        uint16_t *at = (uint16_t *)p + column, v = *at;
        uint32_t r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
        uint32_t under = (r << 19 | r >> 2 << 16) | (g << 10 | g >> 4 << 8) | (b << 3 | b >> 2);
        *at = rgb565(mix(under, color, alpha));
    } else if (fb->format == PIXEL_RGB888) {
        uint8_t *at = p + column * 3;
        put_rgb888(at, mix((uint32_t)at[0] | (uint32_t)at[1] << 8 | (uint32_t)at[2] << 16, color,
                           alpha));
    } else {
        uint32_t *at = (uint32_t *)p + column;
        *at = mix(*at, color, alpha) | (fb->format == PIXEL_ARGB8888 ? 0xff000000 : 0);
    }
}

/* A glyph's bitmap with its corner at the drawn pixel (x, y), cut to the
 * drawn pixels from (left, top) to (right, bottom) that the framebuffer has. */
static void stamp(struct framebuffer *fb, int64_t x, int64_t y, const struct cached_glyph *g,
                  uint32_t color, int64_t left, int64_t top, int64_t right, int64_t bottom) {
    int64_t x0 = x > left ? x : left, y0 = y > top ? y : top;
    int64_t x1 = x + g->width < right ? x + g->width : right;
    int64_t y1 = y + g->height < bottom ? y + g->height : bottom;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > gfx_width(fb)) x1 = gfx_width(fb);
    if (y1 > gfx_height(fb)) y1 = gfx_height(fb);
    if (x1 <= x0 || y1 <= y0) return;
    const uint8_t *alpha = glyph_bytes + g->offset;
    color &= 0xffffff;
    bool fast = !fb->turned && bytes_per_pixel(fb->format) == 4;
    uint32_t opaque = fb->format == PIXEL_ARGB8888 ? 0xff000000 : 0;
    unsigned count = (unsigned)(x1 - x0);
    for (int64_t row = y0; row < y1; ++row) {
        const uint8_t *a = alpha + (size_t)(row - y) * g->width + (size_t)(x0 - x);
        uint32_t *line =
            fast ? (uint32_t *)((uint8_t *)fb->pixels + (size_t)row * fb->stride) + x0 : 0;
        for (unsigned i = 0; i < count; ++i) {
            unsigned cover = a[i];
            if (!cover) continue;
            if (!fast) blend(fb, x0 + i, row, color, cover);
            else if (cover == 255) line[i] = color | opaque;
            else line[i] = mix(line[i], color, cover) | opaque;
        }
    }
}

/* A scale's unit's pixels times 256 on fb, from its rows' pixels. */
static unsigned unit_dot(const struct framebuffer *fb, unsigned scale) {
    uint64_t dot = (uint64_t)scale * 256 * gfx_height(fb) / gfx_rows(fb);
    return dot > UINT16_MAX ? UINT16_MAX + 1u : (unsigned)dot;
}

/* gfx_text's characters, each at its pen: the face's outlines at dot, their
 * size, or for 0 the 5x7 dots. */
static void walk(struct framebuffer *fb, int x, int y, const char *text, unsigned scale,
                 unsigned dot, uint32_t color) {
    int64_t pen_x = x, pen_y = y;
    while (*text) {
        unsigned char c = (unsigned char)*text++;
        if (c == '\n') {
            pen_x = x;
            pen_y += 8 * (int64_t)scale;
            if (pen_y > INT_MAX) return;
            continue;
        }
        /* A glyph wholly outside, descenders and all, draws nothing. */
        if (c != ' ' && pen_x < (int64_t)gfx_columns(fb) && pen_y < (int64_t)gfx_rows(fb) &&
            pen_x + 6 * (int64_t)scale > 0 && pen_y + 10 * (int64_t)scale > 0) {
            const struct cached_glyph *g = dot ? glyph_at(c, dot) : 0;
            if (g)
                stamp(fb, pixel_x(fb, pen_x) + g->left,
                      pixel_y(fb, pen_y + BASELINE_UNITS * (int64_t)scale) + g->top, g, color,
                      0, 0, gfx_width(fb), gfx_height(fb));
            else if (!dot)
                dots(fb, pen_x, pen_y, c, scale, color);
        }
        /* Saturate offscreen horizontal text, while still honoring newlines. */
        if (pen_x <= INT_MAX) pen_x += 6 * (int64_t)scale;
    }
}

void gfx_text_dots(struct framebuffer *fb, int x, int y, const char *text, unsigned scale,
                   uint32_t color) {
    if (!gfx_framebuffer_valid(fb) || !text || !scale || scale > (unsigned)INT_MAX / 8u) return;
    walk(fb, x, y, text, scale, 0, color);
}

void gfx_text(struct framebuffer *fb, int x, int y, const char *text, unsigned scale,
              uint32_t color) {
    if (!gfx_framebuffer_valid(fb) || !text || !scale || scale > (unsigned)INT_MAX / 8u) return;
    unsigned dot = unit_dot(fb, scale);
    if (dot < SMOOTH_DOT || dot > DOT_MOST) {
        walk(fb, x, y, text, scale, 0, color);
        return;
    }
    cache_take();
    walk(fb, x, y, text, scale, dot, color);
    cache_give();
}

void gfx_glyph(struct framebuffer *fb, int x, int y, int width, int height, char c,
               uint32_t color) {
    if (!gfx_framebuffer_valid(fb) || width <= 0 || height <= 0 || c == ' ') return;
    /* A line of the face, FONT_ASCENT above the baseline to FONT_DESCENT
     * below, the box's height. */
    uint64_t dot =
        (uint64_t)height * FONT_UNITS * 256 / (EM_UNITS * (FONT_ASCENT + FONT_DESCENT));
    if (dot >= SMOOTH_DOT && dot <= DOT_MOST) {
        cache_take();
        const struct cached_glyph *g = glyph_at((unsigned char)c, (unsigned)dot);
        if (g) {
            /* The advance centred: its left edge is the pen less font_across's shift. */
            int64_t pen = (int64_t)x + (((int64_t)width * 256 -
                                         font_scaled(FONT_ADVANCE, (unsigned)dot)) / 2 +
                                        font_scaled(ACROSS_SHIFT, (unsigned)dot) + 128) / 256;
            int64_t baseline = (int64_t)y + (font_scaled(FONT_ASCENT, (unsigned)dot) + 128) / 256;
            stamp(fb, pen + g->left, baseline + g->top, g, color, x, y, (int64_t)x + width,
                  (int64_t)y + height);
        }
        cache_give();
        if (g) return;
    }
    /* The dots, a whole pixel or more each, as large as the box holds with
     * a dot's space around them, centred, in the buffer's own pixels. */
    struct framebuffer pixels = *fb;
    pixels.columns = pixels.rows = 0;
    int side = height / 9 < width / 6 ? height / 9 : width / 6;
    if (side < 1) side = 1;
    dots(&pixels, (int64_t)x + (width - 5 * side) / 2, (int64_t)y + (height - 7 * side) / 2,
         (unsigned char)c, (unsigned)side, color);
}

int gfx_glyph_width(int height) {
    if (height <= 0) return 0;
    int64_t line = FONT_ASCENT + FONT_DESCENT;
    return (int)(((int64_t)height * FONT_ADVANCE * 2 + line) / (2 * line));
}

int gfx_text_width(const char *text, unsigned scale) {
    if (!text || !scale || scale > (unsigned)INT_MAX / 8u) return 0;
    uint64_t widest = 0, line = 0;
    for (;; ++text) {
        if (*text && *text != '\n') {
            ++line;
            continue;
        }
        if (line > widest) widest = line;
        line = 0;
        if (!*text) break;
    }
    uint64_t width = widest ? (widest * 6 - 1) * scale : 0;
    return width > INT_MAX ? INT_MAX : (int)width;
}

void gfx_text_within(struct framebuffer *fb, int x, int y, const char *text, unsigned scale,
                     uint32_t color, unsigned width) {
    if (!text) return;
    char line[USER_SURFACE_WIDTH_MAX / 6 + 1];
    uint64_t step = 6ull * scale;
    unsigned n = 0, fit = step ? (unsigned)(width / step) : 0;
    while (n < fit && n < sizeof(line) - 1 && text[n] && text[n] != '\n') {
        line[n] = text[n];
        ++n;
    }
    line[n] = 0;
    gfx_text(fb, x, y, line, scale, color);
}

bool gfx_present(struct framebuffer *visible, const struct framebuffer *completed) {
    if (!gfx_framebuffer_valid(visible) || !gfx_framebuffer_valid(completed) ||
        visible->width != completed->width || visible->height != completed->height ||
        visible->format != completed->format || visible->turned || completed->turned)
        return false;
    uintptr_t dst_start = (uintptr_t)visible->pixels, src_start = (uintptr_t)completed->pixels;
    size_t dst_size = (size_t)visible->stride * visible->height;
    size_t src_size = (size_t)completed->stride * completed->height;
    if (dst_start < src_start + src_size && src_start < dst_start + dst_size) return false;
    /* Copy the geometry: stores through the scanout pointers may alias *visible,
     * which would otherwise force a reload of its width for every pixel. */
    const unsigned bytes = bytes_per_pixel(visible->format);
    const uint32_t width = visible->width, height = visible->height;
    const size_t dst_stride = visible->stride, src_stride = completed->stride;
    volatile uint8_t *dst = (volatile uint8_t *)visible->pixels;
    const uint8_t *src = (const uint8_t *)completed->pixels;
    /* Volatile scanout accesses retain the conditional stores: an unchanged
     * title/button must never be cleared and drawn again. */
    for (uint32_t y = 0; y < height; ++y, dst += dst_stride, src += src_stride) {
        if (bytes == 4) {
            volatile uint32_t *to = (volatile uint32_t *)dst;
            const uint32_t *from = (const uint32_t *)src;
            for (uint32_t x = 0; x < width; ++x)
                if (to[x] != from[x]) to[x] = from[x];
        } else if (bytes == 2) {
            volatile uint16_t *to = (volatile uint16_t *)dst;
            const uint16_t *from = (const uint16_t *)src;
            for (uint32_t x = 0; x < width; ++x)
                if (to[x] != from[x]) to[x] = from[x];
        } else {
            for (size_t i = 0; i < (size_t)width * 3; ++i)
                if (dst[i] != src[i]) dst[i] = src[i];
        }
    }
    return true;
}

/* The kernel's scalers. The apps, which draw with this file too, present
 * through the page host instead. */
#if !__STDC_HOSTED__
/* The largest scanout: QEMU's display, its window's own pixels where they fit
 * here, else the desktop itself up to USER_SURFACE_WIDTH_MAX wide
 * (kernel/virtio_gpu.c); the Nexus 5's 1080x1920 panel on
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

/* count gathered pixels to a row in the scanout's format, at its word phase,
 * as the unturned scaler builds its rows. */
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

/* A tile of n source columns gathered straight into scanout rows, each
 * turn_tile row packed in the scanout's format from byte phase on: 32-bit
 * pixels at phase 0, 24-bit ones at any phase, four to three words once
 * aligned, which takes phase pixels. Count pixels each, from the source rows
 * turn_rows lists. */
/* Source row i's pixels of the tile, byte by byte at their 24-bit places. */
static void gather_rgb888(const uint32_t *src, uint32_t tile, unsigned n, unsigned i,
                          unsigned phase) {
    const uint32_t *p = src + turn_rows[i] + tile;
    for (unsigned k = 0; k < n; ++k) put_rgb888((unsigned char *)turn_tile[k] + phase + 3 * i, p[k]);
}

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

bool gfx_present_scaled_region(struct framebuffer *visible, const struct framebuffer *source,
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
    const uint32_t vw = visible->width, vh = visible->height, sw = source->width,
                   sh = source->height;
    const size_t vs = visible->stride, ss = source->stride;
    const enum pixel_format format = visible->format;
    const unsigned bytes = bytes_per_pixel(format);
    const unsigned char *src = source->pixels;
    unsigned char *dst = visible->pixels;
    if (!left && !top && width == sw && height == sh && vw == sw && vh == sh &&
        format == source->format) {
        if (!start) return gfx_present(visible, source);
        /* The rows from start on, then those before it. */
        struct framebuffer from = *source, to = *visible;
        from.pixels = (unsigned char *)source->pixels + (size_t)start * source->stride;
        from.height = to.height = sh - start;
        if (!gfx_present(&to, &from)) return false;
        from.pixels = source->pixels;
        to.pixels = (unsigned char *)visible->pixels + (size_t)(sh - start) * vs;
        from.height = to.height = start;
        return gfx_present(&to, &from);
    }
    /* ceil(source_edge * destination_extent / source_extent) preserves the
     * full-frame sampling phase for non-integer scaling and clipped regions. */
    unsigned x0 = gfx_scaled_edge(left, vw, sw), x1 = gfx_scaled_edge(left + width, vw, sw);
    unsigned y0 = gfx_scaled_edge(top, vh, sh), y1 = gfx_scaled_edge(top + height, vh, sh);
    if (x0 >= x1 || y0 >= y1) return true;
    for (unsigned x = x0; x < x1; ++x) columns[x] = (uint64_t)x * sw / vw;
    /* The row is built at its scanout row's word phase, the same for every
     * row when the stride is whole words, as the devices' are; a row at
     * another phase is built again. */
    size_t row_bytes = (size_t)(x1 - x0) * bytes;
    uint32_t built = UINT32_MAX, built_phase = 0;
    uint32_t alpha = format == PIXEL_ARGB8888 ? 0xff000000 : 0;
    for (unsigned y = y0; y < y1; ++y) {
        unsigned char *out = dst + (size_t)y * vs + (size_t)x0 * bytes;
        unsigned phase = (unsigned)((uintptr_t)out & 3);
        uint32_t sy = (uint32_t)((uint64_t)y * sh / vh);
        if (sy != built || phase != built_phase) {
            const uint32_t *row =
                (const uint32_t *)(src + (size_t)gfx_ring_row(sy, start, sh) * ss);
            unsigned char *line = (unsigned char *)scaled_row + phase;
            if (bytes == 4) {
                scan_word *to = (scan_word *)line;
                for (unsigned x = x0; x < x1; ++x) *to++ = row[columns[x]] | alpha;
            } else if (bytes == 2) {
                scan_half *to = (scan_half *)line;
                for (unsigned x = x0; x < x1; ++x) *to++ = rgb565(row[columns[x]]);
            } else {
                /* Three bytes a pixel, four pixels to three words once the
                 * line is word-aligned: a byte at a time took the Nexus 5
                 * 8 cycles a pixel, 1.4 ms of the 1.8 a video frame (shown
                 * 1080x608) took to draw. */
                unsigned x = x0;
                for (; x < x1 && ((uintptr_t)line & 3); ++x, line += 3)
                    put_rgb888(line, row[columns[x]]);
                scan_word *to = (scan_word *)line;
                for (; x + 4 <= x1; x += 4, to += 3)
                    pack_rgb888(to, row[columns[x]], row[columns[x + 1]], row[columns[x + 2]],
                                row[columns[x + 3]]);
                line = (unsigned char *)to;
                for (; x < x1; ++x, line += 3) put_rgb888(line, row[columns[x]]);
            }
            built = sy;
            built_phase = phase;
        }
        store_row(out, (const unsigned char *)scaled_row + phase, row_bytes);
    }
    return true;
}

bool gfx_present_scaled(struct framebuffer *visible, const struct framebuffer *source) {
    return source &&
           gfx_present_scaled_region(visible, source, 0, 0, 0, source->width, source->height);
}
#endif
