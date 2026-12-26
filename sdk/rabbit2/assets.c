/* The pictures (PNG, JPEG, KTX2) and sounds (WAV) of an app in Rabbit2. */
#include "internal.h"
#include <stdlib.h>
#include <string.h>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#define STBI_NO_FAILURE_STRINGS
#define STBI_MAX_DIMENSIONS 8192
#include "stb_image.h"

/* ---- KTX2 with BasisLZ and ETC1S, https://registry.khronos.org/KTX/ ---- */

typedef struct {
    uint8_t magic[12];
    uint32_t format, type_size, width, height, depth, layers, faces, levels, scheme;
    uint32_t described[4];
    uint64_t shared, shared_size;
} ktx2_head;

typedef struct {
    uint64_t at, size, plain_size;
} ktx2_level;

/* What a file's pictures share: this, an entry for each, then their colours,
 * patterns and codes. */
typedef struct {
    uint16_t endpoints, selectors;
    uint32_t endpoints_size, selectors_size, codes_size, more_size;
} ktx2_shared;

typedef struct {
    uint32_t flags, color, color_size, alpha, alpha_size;
} ktx2_image;

/* Bits, the lowest of each byte first. bad stays true once anything is wrong,
 * and what is read then means nothing: a look at it at the end is enough. */
typedef struct {
    const uint8_t *next, *end;
    uint32_t hold;
    int held;
    bool bad;
} bits_t;

/* A Huffman code. */
typedef struct {
    uint16_t lengths[17]; /* how many symbols have a code of this length */
    uint16_t *symbols;    /* in the order of their codes */
} code_t;

typedef struct {
    uint32_t endpoints, selectors, history;
    uint8_t (*endpoint)[4]; /* red, green and blue of 5 bits, and a row of brightness */
    uint8_t (*selector)[4]; /* a row of four pixels each, 2 bits for a pixel */
    code_t prediction, delta, pick, run;
} etc1s_t;

static uint32_t take(bits_t *b, int count) {
    while (b->held < count) {
        if (b->next < b->end) b->hold |= (uint32_t)*b->next++ << b->held;
        else b->bad = true;
        b->held += 8;
    }
    uint32_t value = b->hold & ((1u << count) - 1);
    b->hold >>= count;
    b->held -= count;
    return value;
}

/* A number in pieces of so many bits, each with a bit for another to come. */
static uint32_t take_long(bits_t *b, int piece, uint32_t most) {
    uint32_t value = 0;
    for (int shift = 0; shift < 28; shift += piece) {
        value |= take(b, piece) << shift;
        if (take(b, 1)) continue;
        if (value > most) break;
        return value;
    }
    b->bad = true;
    return 0;
}

static void make_code(bits_t *b, code_t *c, const uint8_t *sizes, uint32_t count) {
    uint32_t at[18] = {0}, room = 1;
    memset(c, 0, sizeof(*c));
    for (uint32_t i = 0; i < count; i++) c->lengths[sizes[i]]++;
    c->lengths[0] = 0;
    for (int length = 1; length <= 16; length++) {
        room *= 2;
        if (c->lengths[length] > room) b->bad = true;
        room -= c->lengths[length];
        at[length + 1] = at[length] + c->lengths[length];
    }
    c->symbols = b->bad ? NULL : (uint16_t *)malloc((at[17] + 1) * sizeof(uint16_t));
    if (!c->symbols) b->bad = true;
    for (uint32_t i = 0; i < count && !b->bad; i++) {
        if (sizes[i]) c->symbols[at[sizes[i]]++] = (uint16_t)i;
    }
}

static uint32_t take_symbol(bits_t *b, const code_t *c) {
    uint32_t code = 0, first = 0, index = 0;
    for (int length = 1; length <= 16; length++) {
        code = code * 2 + take(b, 1);
        first *= 2;
        if (code < first + c->lengths[length]) return c->symbols[index + code - first];
        index += c->lengths[length];
        first += c->lengths[length];
    }
    b->bad = true;
    return 0;
}

static void take_code(bits_t *b, code_t *c) {
    static const uint8_t order[21] = {
        17, 18, 19, 20, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15, 16,
    };
    static uint8_t sizes[1 << 14];
    uint8_t short_sizes[21] = {0};
    code_t lengths;
    uint32_t count = take(b, 14), used = count ? take(b, 5) : 0;
    memset(c, 0, sizeof(*c));
    if (used > 21) b->bad = true;
    if (!count || b->bad) return;
    for (uint32_t i = 0; i < used; i++) short_sizes[order[i]] = (uint8_t)take(b, 3);
    make_code(b, &lengths, short_sizes, 21);
    for (uint32_t at = 0; at < count && !b->bad;) {
        uint32_t symbol = take_symbol(b, &lengths), run = 1;
        uint8_t size = (uint8_t)symbol;
        if (symbol > 16) { /* a run of zeros, or of the size before */
            run = symbol == 17 ? take(b, 3) + 3 : symbol == 18 ? take(b, 7) + 11 :
                  symbol == 19 ? take(b, 2) + 3 : take(b, 7) + 7;
            size = symbol > 18 && at ? sizes[at - 1] : 0;
            if ((symbol > 18 && !size) || run > count - at) {
                b->bad = true;
                break;
            }
        }
        memset(sizes + at, size, run);
        at += run;
    }
    free(lengths.symbols);
    make_code(b, c, sizes, count);
}

static bool read_endpoints(etc1s_t *t, bits_t b) {
    code_t color[3], kind;
    uint32_t last[4] = {16, 16, 16, 0};
    for (int c = 0; c < 3; c++) take_code(&b, &color[c]);
    take_code(&b, &kind);
    bool gray = take(&b, 1);
    for (uint32_t i = 0; i < t->endpoints && !b.bad; i++) {
        last[3] = (last[3] + take_symbol(&b, &kind)) & 7;
        for (int c = 0; c < (gray ? 1 : 3); c++) {
            const code_t *step = &color[last[c] <= 9 ? 0 : last[c] <= 21 ? 1 : 2];
            last[c] = (last[c] + take_symbol(&b, step)) & 31;
        }
        if (gray) last[1] = last[2] = last[0];
        for (int c = 0; c < 4; c++) t->endpoint[i][c] = (uint8_t)last[c];
    }
    for (int c = 0; c < 3; c++) free(color[c].symbols);
    free(kind.symbols);
    return !b.bad;
}

static bool read_selectors(etc1s_t *t, bits_t b) {
    code_t change = {0};
    if (take(&b, 2)) return false; /* those of another file, or mixed ones */
    bool plain = take(&b, 1);
    if (!plain) take_code(&b, &change);
    for (uint32_t i = 0; i < t->selectors && !b.bad; i++) {
        for (int row = 0; row < 4; row++) {
            t->selector[i][row] = (uint8_t)(plain || i == 0 ? take(&b, 8) :
                                            take_symbol(&b, &change) ^ t->selector[i - 1][row]);
        }
    }
    free(change.symbols);
    return !b.bad;
}

static bool read_codes(etc1s_t *t, bits_t b) {
    take_code(&b, &t->prediction);
    take_code(&b, &t->delta);
    take_code(&b, &t->pick);
    take_code(&b, &t->run);
    t->history = take(&b, 13);
    return !b.bad && t->history > 0;
}

/* Four by four pixels, or the w by h of them within the picture. */
static void draw_block(const uint8_t end[4], const uint8_t picks[4], uint8_t *out, uint32_t width,
                       uint32_t w, uint32_t h, bool alpha) {
    static const int16_t brightness[8][4] = {
        {-8, -2, 2, 8},     {-17, -5, 5, 17},   {-29, -9, 9, 29},     {-42, -13, 13, 42},
        {-60, -18, 18, 60}, {-80, -24, 24, 80}, {-106, -33, 33, 106}, {-183, -47, 47, 183},
    };
    uint8_t colors[4][4];
    for (int i = 0; i < 16; i++) {
        int level = 255, c = i % 4;
        if (c < 3) level = (end[c] << 3 | end[c] >> 2) + brightness[end[3]][i / 4];
        colors[i / 4][c] = (uint8_t)(level < 0 ? 0 : level > 255 ? 255 : level);
    }
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            const uint8_t *color = colors[picks[y] >> x * 2 & 3];
            uint8_t *to = out + ((size_t)y * width + x) * 4;
            if (alpha) to[3] = color[1];
            else memcpy(to, color, 4);
        }
    }
}

static bool read_picture(const etc1s_t *t, bits_t b, uint32_t width, uint32_t height, uint8_t *out,
                         bool alpha) {
    uint32_t across = (width + 3) / 4, down = (height + 3) / 4, blocks = across * down;
    uint32_t prediction = 0, last = 0, predicted = 0, same = 0, end = 0, newest = t->history / 2;
    /* The endpoints of this row's blocks and the row's above, after a first
     * one that is none, as are those above the first row. */
    uint16_t *rows = (uint16_t *)malloc((across + 1) * 2 * sizeof(uint16_t));
    uint8_t *below = (uint8_t *)malloc(across); /* the next row's predictions */
    uint32_t *recent = (uint32_t *)calloc(t->history, sizeof(uint32_t)); /* selectors */
    if (!rows || !below || !recent) b.bad = true;
    else memset(rows, 0xFF, (across + 1) * 2 * sizeof(uint16_t));
    for (uint32_t i = 0; i < blocks && !b.bad; i++) {
        uint32_t x = i % across, y = i / across, selector = t->selectors;
        uint16_t *row = rows + (y & 1) * (across + 1), *above = rows + (~y & 1) * (across + 1);

        /* A symbol says for two by two blocks where their endpoints are from. */
        if (!(x & 1) && y & 1) {
            prediction = below[x];
        } else if (!(x & 1)) {
            if (predicted) {
                predicted--;
            } else {
                uint32_t symbol = take_symbol(&b, &t->prediction);
                if (symbol > 256) b.bad = true;
                else if (symbol == 256) predicted = take_long(&b, 4, blocks) + 2;
                else last = symbol;
            }
            prediction = last;
            below[x] = (uint8_t)(prediction >> 4);
        }
        switch (prediction & 3) {
            case 0: end = row[x]; break;
            case 1: end = above[x + 1]; break;
            case 2: end = above[x]; break;
            case 3:
                end += take_symbol(&b, &t->delta);
                if (end >= t->endpoints) end -= t->endpoints;
        }
        prediction >>= 2;
        row[x + 1] = (uint16_t)end;

        uint32_t pick = t->selectors; /* the last one again */
        if (same) {
            same--;
        } else {
            pick = take_symbol(&b, &t->pick);
            if (pick == t->selectors + t->history) {
                uint32_t run = take_symbol(&b, &t->run);
                if (run > 63) b.bad = true;
                same = (run == 63 ? take_long(&b, 7, blocks) : run) + 2;
                pick = t->selectors;
            }
        }
        if (pick < t->selectors) {
            selector = recent[newest++] = pick;
            if (newest == t->history) newest = t->history / 2;
        } else if ((pick -= t->selectors) < t->history) {
            selector = recent[pick];
            recent[pick] = recent[pick / 2];
            recent[pick / 2] = selector;
        }
        if (b.bad || end >= t->endpoints || selector >= t->selectors) {
            b.bad = true;
            break;
        }
        uint32_t w = width - x * 4, h = height - y * 4;
        draw_block(t->endpoint[end], t->selector[selector], out + ((size_t)y * width + x) * 16,
                   width, w < 4 ? w : 4, h < 4 ? h : 4, alpha);
    }
    free(recent);
    free(below);
    free(rows);
    return !b.bad;
}

static bool inside(uint64_t at, uint64_t size, uint64_t total) {
    return at <= total && size <= total - at;
}

static bits_t span(const uint8_t *data, uint64_t at, uint64_t size) {
    return (bits_t){.next = data + at, .end = data + at + size};
}

static uint8_t *decode_ktx2(const uint8_t *data, size_t len, uint32_t *w, uint32_t *h) {
    ktx2_head head;
    ktx2_level level;
    ktx2_shared s;
    ktx2_image im;
    if (len < sizeof(head) + sizeof(level)) return NULL;
    memcpy(&head, data, sizeof(head));
    memcpy(&level, data + sizeof(head), sizeof(level));
    uint32_t levels = head.levels ? head.levels : 1;
    size_t begin = sizeof(s) + sizeof(im) * levels;
    if (head.format != 0 || head.scheme != 1 || head.depth != 0 ||
        head.layers > 1 || head.faces != 1 || levels > 14 ||
        !head.width || !head.height || head.width > 4096 || head.height > 4096 ||
        !inside(sizeof(head), sizeof(level) * levels, len) || !inside(level.at, level.size, len) ||
        !inside(head.shared, head.shared_size, len) || head.shared_size < begin) return NULL;
    const uint8_t *shared = data + head.shared, *pictures = data + level.at;
    memcpy(&s, shared, sizeof(s));
    memcpy(&im, shared + sizeof(s), sizeof(im));
    uint64_t selectors = (uint64_t)begin + s.endpoints_size, codes = selectors + s.selectors_size;
    if (!s.endpoints || !s.selectors || codes + s.codes_size > head.shared_size ||
        !inside(im.color, im.color_size, level.size) ||
        (im.alpha_size && !inside(im.alpha, im.alpha_size, level.size))) return NULL;

    etc1s_t t = {.endpoints = s.endpoints, .selectors = s.selectors};
    t.endpoint = (uint8_t (*)[4])malloc(s.endpoints * sizeof(*t.endpoint));
    t.selector = (uint8_t (*)[4])malloc(s.selectors * sizeof(*t.selector));
    uint8_t *out = (uint8_t *)malloc((size_t)head.width * head.height * 4);
    bits_t color = span(pictures, im.color, im.color_size);
    bits_t alpha = span(pictures, im.alpha, im.alpha_size);
    bool ok = t.endpoint && t.selector && out &&
              read_endpoints(&t, span(shared, begin, s.endpoints_size)) &&
              read_selectors(&t, span(shared, selectors, s.selectors_size)) &&
              read_codes(&t, span(shared, codes, s.codes_size)) &&
              read_picture(&t, color, head.width, head.height, out, false) &&
              (!im.alpha_size || read_picture(&t, alpha, head.width, head.height, out, true));
    free(t.prediction.symbols);
    free(t.delta.symbols);
    free(t.pick.symbols);
    free(t.run.symbols);
    free(t.selector);
    free(t.endpoint);
    if (!ok) {
        free(out);
        return NULL;
    }
    *w = head.width;
    *h = head.height;
    return out;
}

uint8_t *r2_decode_image_mem(const uint8_t *data, size_t len, uint32_t *w, uint32_t *h) {
    int iw, ih, parts;
    static const char ktx2[] = "\xABKTX 20\xBB\r\n\x1A\n";
    if (len > R2_ASSET_MAX) return NULL;
    if (len >= 12 && memcmp(data, ktx2, 12) == 0) return decode_ktx2(data, len, w, h);
    uint8_t *rgba = stbi_load_from_memory(data, (int)len, &iw, &ih, &parts, 4);
    if (!rgba) return NULL;
    *w = (uint32_t)iw;
    *h = (uint32_t)ih;
    return rgba;
}

/* ---- WAV ---- */

typedef struct {
    uint16_t format, channels;
    uint32_t rate, bytes;
    uint16_t block, bits;
} wav_format;

static float wav_sample(const wav_format *f, const uint8_t *pcm, uint32_t frame, unsigned side) {
    size_t sample = f->channels == 2 ? (size_t)frame * 2 + side : frame;
    const uint8_t *at = pcm + sample * (f->bits / 8);
    int16_t whole;
    float v;
    if (f->bits == 8) return (float)(*at - 128) / 128.0f;
    if (f->bits == 32) {
        memcpy(&v, at, sizeof(v));
        return v;
    }
    memcpy(&whole, at, sizeof(whole));
    return (float)whole / 32768.0f;
}

/* As the kernel plays it: 48,000 pairs of samples a second. */
int16_t *r2_decode_wav_mem(const uint8_t *data, size_t len, uint32_t *out_frames) {
    wav_format f = {0};
    const uint8_t *pcm = NULL;
    uint32_t frames = 0, pcm_size = 0;
    if (len < 44 || memcmp(data, "RIFF", 4) != 0 || memcmp(data + 8, "WAVE", 4) != 0) return NULL;
    for (size_t at = 12; at + 8 <= len;) {
        const uint8_t *chunk = data + at;
        uint32_t size;
        memcpy(&size, chunk + 4, sizeof(size));
        at += 8;
        if (size > len - at) break;
        if (memcmp(chunk, "fmt ", 4) == 0 && size >= sizeof(f)) memcpy(&f, data + at, sizeof(f));
        if (memcmp(chunk, "data", 4) == 0) {
            pcm = data + at;
            pcm_size = size;
        }
        at += size + (size & 1);
    }
    bool known = f.format == 1 ? f.bits == 8 || f.bits == 16 : f.format == 3 && f.bits == 32;
    if (!known || f.channels < 1 || f.channels > 2 || f.rate < 4000 || f.rate > 192000) return NULL;
    frames = pcm_size / (f.channels * (f.bits / 8u));
    uint64_t count = ((uint64_t)frames * 48000 + f.rate / 2) / f.rate;
    if (!count || count > 48000 * 300) return NULL;
    int16_t *out = (int16_t *)malloc((size_t)count * 2 * sizeof(int16_t));
    if (!out) return NULL;
    double step = (double)f.rate / 48000.0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t at = (uint32_t)(i * step);
        if (at >= frames) at = frames - 1;
        float part = (float)(i * step - at);
        for (unsigned side = 0; side < 2; side++) {
            float a = wav_sample(&f, pcm, at, side);
            float b = wav_sample(&f, pcm, at + 1 < frames ? at + 1 : at, side);
            out[i * 2 + side] = r2_pcm16(a + (b - a) * part);
        }
    }
    *out_frames = (uint32_t)count;
    return out;
}
