#include "jpeg.h"
#include <stdbool.h>
#include <string.h>

/* The encoder (jpeg.h). An MCU is 16 by 16 pixels: four luma blocks, then
 * one of each chroma averaged over 2 by 2 pixels. Past the picture's right
 * and bottom edges its last column and row repeat. */

static const uint8_t zigzag[64] = {0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18,
                                   11, 4,  5,  12, 19, 26, 33, 40, 48, 41, 34, 27, 20,
                                   13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43,
                                   36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45,
                                   38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

/* Annex K.1's tables, in natural order. */
static const uint8_t base_tables[2][64] = {
    {16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55, 14, 13, 16, 24, 40, 57,
     69, 56, 14, 17, 22, 29, 51, 87, 80, 62, 18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64,
     81, 104, 113, 92, 49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99},
    {17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99,
     99, 99, 47, 66, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
     99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99}};

/* Annex K.3's Huffman tables: how many codes of each length 1 to 16, then
 * their symbols; luma's, then chroma's. */
static const uint8_t dc_counts[2][16] = {{0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0},
                                         {0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0}};
static const uint8_t dc_symbols[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
static const uint8_t ac_counts[2][16] = {{0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d},
                                         {0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77}};
static const uint8_t ac_symbols[2][162] = {
    {0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61,
     0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52,
     0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25,
     0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45,
     0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64,
     0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83,
     0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99,
     0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6,
     0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3,
     0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8,
     0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa},
    {0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61,
     0x71, 0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33,
     0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18,
     0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44,
     0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63,
     0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a,
     0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97,
     0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4,
     0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca,
     0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7,
     0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa}};

struct huffman {
    uint16_t code[256];
    uint8_t size[256];
};

/* DC luma, AC luma, DC chroma, AC chroma. */
static struct huffman huffman[4];

/* Annex C: codes count up through each length, by the symbols' order. */
static void huffman_build(struct huffman *h, const uint8_t counts[16], const uint8_t *symbols) {
    unsigned code = 0;
    for (unsigned length = 1; length <= 16; ++length, code <<= 1)
        for (unsigned i = 0; i < counts[length - 1]; ++i, ++symbols) {
            h->code[*symbols] = (uint16_t)code++;
            h->size[*symbols] = (uint8_t)length;
        }
}

void jpeg_quality_set(struct jpeg_quality *q, unsigned quality) {
    if (!huffman[0].size[0]) {
        for (unsigned t = 0; t < 2; ++t) {
            huffman_build(&huffman[2 * t], dc_counts[t], dc_symbols);
            huffman_build(&huffman[2 * t + 1], ac_counts[t], ac_symbols[t]);
        }
    }
    if (quality < 1) quality = 1;
    if (quality > 100) quality = 100;
    unsigned scale = quality < 50 ? 5000 / quality : 200 - 2 * quality;
    for (unsigned t = 0; t < 2; ++t)
        for (unsigned k = 0; k < 64; ++k) {
            unsigned n = zigzag[k], step = (base_tables[t][n] * scale + 50) / 100;
            if (step < 1) step = 1;
            if (step > 255) step = 255;
            q->tables[t][k] = (uint8_t)step;
            q->reciprocals[t][n] = (uint16_t)((65536 + 4 * step) / (8 * step));
        }
}

/* libjpeg's accurate integer DCT (jfdctint.c): its results are the true
 * DCT's times 8. */
enum { CONST_BITS = 13, PASS1_BITS = 2 };
#define DESCALE(x, n) (((x) + (1 << ((n) - 1))) >> (n))

/* One of the DCT's passes: a row's, or a column's once the rows' are done. */
static void dct_pass(int32_t *d, bool rows) {
    unsigned step = rows ? 1 : 8, shift = rows ? CONST_BITS - PASS1_BITS : CONST_BITS + PASS1_BITS;
    int32_t t0 = d[0] + d[7 * step], t7 = d[0] - d[7 * step];
    int32_t t1 = d[step] + d[6 * step], t6 = d[step] - d[6 * step];
    int32_t t2 = d[2 * step] + d[5 * step], t5 = d[2 * step] - d[5 * step];
    int32_t t3 = d[3 * step] + d[4 * step], t4 = d[3 * step] - d[4 * step];
    int32_t t10 = t0 + t3, t13 = t0 - t3, t11 = t1 + t2, t12 = t1 - t2;
    if (rows) {
        d[0] = (t10 + t11) * (1 << PASS1_BITS);
        d[4 * step] = (t10 - t11) * (1 << PASS1_BITS);
    } else {
        d[0] = DESCALE(t10 + t11, PASS1_BITS);
        d[4 * step] = DESCALE(t10 - t11, PASS1_BITS);
    }
    int32_t z1 = (t12 + t13) * 4433;
    d[2 * step] = DESCALE(z1 + t13 * 6270, shift);
    d[6 * step] = DESCALE(z1 - t12 * 15137, shift);
    int32_t z5 = (t4 + t5 + t6 + t7) * 9633;
    int32_t a = (t4 + t7) * -7373, b = (t5 + t6) * -20995;
    int32_t c = (t4 + t6) * -16069 + z5, e = (t5 + t7) * -3196 + z5;
    d[7 * step] = DESCALE(t4 * 2446 + a + c, shift);
    d[5 * step] = DESCALE(t5 * 16819 + b + e, shift);
    d[3 * step] = DESCALE(t6 * 25172 + b + c, shift);
    d[step] = DESCALE(t7 * 12299 + a + e, shift);
}

static void dct(int32_t *block) {
    for (unsigned row = 0; row < 8; ++row) dct_pass(block + 8 * row, true);
    for (unsigned column = 0; column < 8; ++column) dct_pass(block + column, false);
}

struct writer {
    uint8_t *out;
    uint32_t bits;
    unsigned count;
};

/* Bits, most significant first; a 0xff byte is followed by a zero. */
static void emit(struct writer *w, uint32_t value, unsigned size) {
    w->bits = w->bits << size | value;
    w->count += size;
    while (w->count >= 8) {
        w->count -= 8;
        uint8_t byte = (uint8_t)(w->bits >> w->count);
        *w->out++ = byte;
        if (byte == 0xff) *w->out++ = 0;
    }
}

/* A value in a category's bits: its magnitude's, ones' complement when
 * negative (F.1.2.1). */
static void number(struct writer *w, const struct huffman *h, unsigned run, int32_t value) {
    uint32_t magnitude = (uint32_t)(value < 0 ? -value : value);
    unsigned size = magnitude ? 32 - (unsigned)__builtin_clz(magnitude) : 0;
    unsigned symbol = run << 4 | size;
    emit(w, h->code[symbol], h->size[symbol]);
    if (size) emit(w, (uint32_t)(value < 0 ? value - 1 : value) & ((1u << size) - 1), size);
}

/* A block on table 0 (luma) or 1 (chroma), after the last of its
 * component, whose DC value is at previous. */
static void block(struct writer *w, const struct jpeg_quality *q, unsigned table, int32_t *data,
                  int32_t *previous) {
    dct(data);
    const uint16_t *reciprocals = q->reciprocals[table];
    const struct huffman *dc = &huffman[2 * table], *ac = &huffman[2 * table + 1];
    unsigned run = 0;
    for (unsigned k = 0; k < 64; ++k) {
        unsigned n = zigzag[k];
        int32_t c = data[n];
        int32_t v = (int32_t)(((uint32_t)(c < 0 ? -c : c) * reciprocals[n] + 32768) >> 16);
        /* Baseline's largest AC category is 10 bits. */
        if (k && v > 1023) v = 1023;
        if (c < 0) v = -v;
        if (!k) {
            number(w, dc, 0, v - *previous);
            *previous = v;
        } else if (!v) ++run;
        else {
            for (; run >= 16; run -= 16) emit(w, ac->code[0xf0], ac->size[0xf0]);
            number(w, ac, run, v);
            run = 0;
        }
    }
    if (run) emit(w, ac->code[0], ac->size[0]); /* end of block */
}

/* The header's segments' lengths, each counting its own two bytes, and
 * the header's bytes: the start of image, then each segment's marker. */
enum {
    QUANTIZATION_LENGTH = 2 + 2 * (1 + 64),
    FRAME_LENGTH = 2 + 6 + 9,
    HUFFMAN_LENGTH = 2 + 2 * (1 + 16 + 12) + 2 * (1 + 16 + 162),
    SCAN_LENGTH = 2 + 10,
    HEADER_BYTES = 2 + 4 * 2 + QUANTIZATION_LENGTH + FRAME_LENGTH + HUFFMAN_LENGTH + SCAN_LENGTH,
    /* An MCU's six blocks, each at most a DC code and value and 63 AC codes
     * and values of 26 bits, every byte stuffed. */
    MCU_BYTES_MAX = 6 * 2 * (22 + 63 * 26 + 7) / 8
};

static uint8_t *put16(uint8_t *out, unsigned value) {
    *out++ = (uint8_t)(value >> 8);
    *out++ = (uint8_t)value;
    return out;
}

static uint8_t *marker(uint8_t *out, uint8_t type, unsigned length) {
    *out++ = 0xff;
    *out++ = type;
    return put16(out, length);
}

static uint8_t *header(uint8_t *out, const struct jpeg_quality *q, unsigned width,
                       unsigned height) {
    *out++ = 0xff;
    *out++ = 0xd8; /* start of image */
    out = marker(out, 0xdb, QUANTIZATION_LENGTH);
    for (unsigned t = 0; t < 2; ++t) {
        *out++ = (uint8_t)t;
        memcpy(out, q->tables[t], 64);
        out += 64;
    }
    /* 8-bit samples; Y is 1 with 2 by 2 samples an MCU, Cb and Cr 2 and 3
     * with one, on table 1. */
    static const uint8_t components[10] = {3, 1, 0x22, 0, 2, 0x11, 1, 3, 0x11, 1};
    out = marker(out, 0xc0, FRAME_LENGTH);
    *out++ = 8;
    out = put16(put16(out, height), width);
    memcpy(out, components, sizeof(components));
    out += sizeof(components);
    out = marker(out, 0xc4, HUFFMAN_LENGTH);
    for (unsigned t = 0; t < 2; ++t) {
        *out++ = (uint8_t)t;
        memcpy(out, dc_counts[t], 16);
        memcpy(out + 16, dc_symbols, 12);
        out += 28;
        *out++ = (uint8_t)(0x10 | t);
        memcpy(out, ac_counts[t], 16);
        memcpy(out + 16, ac_symbols[t], 162);
        out += 178;
    }
    static const uint8_t scan[10] = {3, 1, 0x00, 2, 0x11, 3, 0x11, 0, 63, 0};
    _Static_assert(SCAN_LENGTH == 2 + sizeof(scan), "the scan's header");
    out = marker(out, 0xda, SCAN_LENGTH);
    memcpy(out, scan, sizeof(scan));
    return out + sizeof(scan);
}

size_t jpeg_encode(const struct jpeg_quality *q, const uint32_t *pixels, size_t stride,
                   unsigned width, unsigned height, uint8_t *out, size_t room) {
    if (!width || !height || width > 65535 || height > 65535 || room < HEADER_BYTES + 2) return 0;
    uint8_t *begin = out, *end = out + room;
    struct writer w = {header(out, q, width, height), 0, 0};
    int32_t previous[3] = {0, 0, 0};
    for (unsigned y0 = 0; y0 < height; y0 += 16)
        for (unsigned x0 = 0; x0 < width; x0 += 16) {
            if ((size_t)(end - w.out) < MCU_BYTES_MAX + 4) return 0;
            int32_t luma[4][64], chroma[2][64], sums[3][64] = {{0}};
            for (unsigned j = 0; j < 16; ++j) {
                unsigned y = y0 + j < height ? y0 + j : height - 1;
                const uint32_t *row = pixels + (size_t)y * stride;
                for (unsigned i = 0; i < 16; ++i) {
                    uint32_t p = row[x0 + i < width ? x0 + i : width - 1];
                    int32_t r = p >> 16 & 255, g = p >> 8 & 255, b = p & 255;
                    luma[(j >> 3) * 2 + (i >> 3)][(j & 7) * 8 + (i & 7)] =
                        ((19595 * r + 38470 * g + 7471 * b + 32768) >> 16) - 128;
                    unsigned c = (j >> 1) * 8 + (i >> 1);
                    sums[0][c] += r;
                    sums[1][c] += g;
                    sums[2][c] += b;
                }
            }
            /* Cb and Cr less their 128, from four pixels' sums. */
            for (unsigned c = 0; c < 64; ++c) {
                int32_t r = sums[0][c], g = sums[1][c], b = sums[2][c];
                chroma[0][c] = (-11059 * r - 21709 * g + 32768 * b + (1 << 17)) >> 18;
                chroma[1][c] = (32768 * r - 27439 * g - 5329 * b + (1 << 17)) >> 18;
            }
            for (unsigned k = 0; k < 4; ++k) block(&w, q, 0, luma[k], &previous[0]);
            block(&w, q, 1, chroma[0], &previous[1]);
            block(&w, q, 1, chroma[1], &previous[2]);
        }
    if (w.count) emit(&w, (1u << (8 - w.count)) - 1, 8 - w.count); /* ones to the byte's end */
    *w.out++ = 0xff;
    *w.out++ = 0xd9; /* end of image */
    return (size_t)(w.out - begin);
}
