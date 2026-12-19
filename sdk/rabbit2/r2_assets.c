/* Rabbit2 asset loaders: stb_image (PNG/JPEG), KTX2 (ETC1S/BasisLZ), WAV resampler, and animated .glb parser. */
#include "r2_model.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#define STBI_NO_FAILURE_STRINGS
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-value"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wshift-negative-value"
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif
#include "stb_image.h"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

/* ---- Matrix & Quaternion Helpers ---- */

void r2_mat4_identity(float out[16]) {
    memset(out, 0, 16 * sizeof(float));
    out[0] = out[5] = out[10] = out[15] = 1.0f;
}

void r2_mat4_mul(float out[16], const float a[16], const float b[16]) {
    float r[16];
    for (int col = 0; col < 4; col++) {
        for (int row = 0; row < 4; row++) {
            r[col * 4 + row] =
                a[0 * 4 + row] * b[col * 4 + 0] +
                a[1 * 4 + row] * b[col * 4 + 1] +
                a[2 * 4 + row] * b[col * 4 + 2] +
                a[3 * 4 + row] * b[col * 4 + 3];
        }
    }
    memcpy(out, r, sizeof(r));
}

void r2_mat4_from_trs(float out[16], const float t[3], const float q[4], const float s[3]) {
    float x = q[0], y = q[1], z = q[2], w = q[3];
    float xx = x * x, yy = y * y, zz = z * z;
    float xy = x * y, xz = x * z, yz = y * z;
    float wx = w * x, wy = w * y, wz = w * z;

    out[0]  = (1.0f - 2.0f * (yy + zz)) * s[0];
    out[1]  = (2.0f * (xy + wz)) * s[0];
    out[2]  = (2.0f * (xz - wy)) * s[0];
    out[3]  = 0.0f;

    out[4]  = (2.0f * (xy - wz)) * s[1];
    out[5]  = (1.0f - 2.0f * (xx + zz)) * s[1];
    out[6]  = (2.0f * (yz + wx)) * s[1];
    out[7]  = 0.0f;

    out[8]  = (2.0f * (xz + wy)) * s[2];
    out[9]  = (2.0f * (yz - wx)) * s[2];
    out[10] = (1.0f - 2.0f * (xx + yy)) * s[2];
    out[11] = 0.0f;

    out[12] = t[0];
    out[13] = t[1];
    out[14] = t[2];
    out[15] = 1.0f;
}

void r2_mat4_transform_point(float out[3], const float m[16], const float p[3]) {
    float x = m[0] * p[0] + m[4] * p[1] + m[8]  * p[2] + m[12];
    float y = m[1] * p[0] + m[5] * p[1] + m[9]  * p[2] + m[13];
    float z = m[2] * p[0] + m[6] * p[1] + m[10] * p[2] + m[14];
    out[0] = x; out[1] = y; out[2] = z;
}

/* Pack column-major affine 4x4 into 3 row-major vec4s for GLES3 skinning shader. */
void r2_mat4_to_3x4_rows(float out_rows[12], const float m[16]) {
    out_rows[0]  = m[0]; out_rows[1]  = m[4]; out_rows[2]  = m[8];  out_rows[3]  = m[12];
    out_rows[4]  = m[1]; out_rows[5]  = m[5]; out_rows[6]  = m[9];  out_rows[7]  = m[13];
    out_rows[8]  = m[2]; out_rows[9]  = m[6]; out_rows[10] = m[10]; out_rows[11] = m[14];
}

static void quat_norm(float q[4]) {
    float len = sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (len > 1e-8f) {
        float inv = 1.0f / len;
        q[0] *= inv; q[1] *= inv; q[2] *= inv; q[3] *= inv;
    } else {
        q[0] = q[1] = q[2] = 0.0f;
        q[3] = 1.0f;
    }
}

static void quat_slerp_raw(float out[4], const float a[4], const float b[4], float t) {
    float bx = b[0], by = b[1], bz = b[2], bw = b[3];
    float dot = a[0] * bx + a[1] * by + a[2] * bz + a[3] * bw;
    if (dot < 0.0f) {
        dot = -dot;
        bx = -bx; by = -by; bz = -bz; bw = -bw;
    }
    float w0, w1;
    if (dot > 0.9995f) {
        w0 = 1.0f - t;
        w1 = t;
    } else {
        float theta = acosf(dot > 1.0f ? 1.0f : dot);
        float inv_sin = 1.0f / sinf(theta);
        w0 = sinf((1.0f - t) * theta) * inv_sin;
        w1 = sinf(t * theta) * inv_sin;
    }
    out[0] = a[0] * w0 + bx * w1;
    out[1] = a[1] * w0 + by * w1;
    out[2] = a[2] * w0 + bz * w1;
    out[3] = a[3] * w0 + bw * w1;
    quat_norm(out);
}

void r2_mat4_decompose_trs(const float m[16], float t[3], float r[4], float s[3]) {
    t[0] = m[12]; t[1] = m[13]; t[2] = m[14];
    float sx = sqrtf(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]);
    float sy = sqrtf(m[4] * m[4] + m[5] * m[5] + m[6] * m[6]);
    float sz = sqrtf(m[8] * m[8] + m[9] * m[9] + m[10] * m[10]);
    /* Check determinant sign for reflection. */
    float det = m[0] * (m[5] * m[10] - m[6] * m[9]) -
                m[4] * (m[1] * m[10] - m[2] * m[9]) +
                m[8] * (m[1] * m[6]  - m[2] * m[5]);
    if (det < 0.0f) sz = -sz;
    s[0] = sx; s[1] = sy; s[2] = sz;

    float r00 = sx > 1e-8f ? m[0] / sx : 1.0f;
    float r10 = sx > 1e-8f ? m[1] / sx : 0.0f;
    float r20 = sx > 1e-8f ? m[2] / sx : 0.0f;
    float r01 = sy > 1e-8f ? m[4] / sy : 0.0f;
    float r11 = sy > 1e-8f ? m[5] / sy : 1.0f;
    float r21 = sy > 1e-8f ? m[6] / sy : 0.0f;
    float r02 = fabsf(sz) > 1e-8f ? m[8] / sz : 0.0f;
    float r12 = fabsf(sz) > 1e-8f ? m[9] / sz : 0.0f;
    float r22 = fabsf(sz) > 1e-8f ? m[10] / sz : 1.0f;

    float tr = r00 + r11 + r22;
    r[0] = r[1] = r[2] = 0.0f;
    r[3] = 1.0f;
    if (tr > 0.0f) {
        float k = sqrtf(tr + 1.0f) * 2.0f;
        if (k > 1e-8f) {
            r[3] = 0.25f * k;
            r[0] = (r21 - r12) / k;
            r[1] = (r02 - r20) / k;
            r[2] = (r10 - r01) / k;
        }
    } else if (r00 > r11 && r00 > r22) {
        float d = 1.0f + r00 - r11 - r22;
        if (d > 1e-12f) {
            float k = sqrtf(d) * 2.0f;
            r[3] = (r21 - r12) / k;
            r[0] = 0.25f * k;
            r[1] = (r01 + r10) / k;
            r[2] = (r02 + r20) / k;
        }
    } else if (r11 > r22) {
        float d = 1.0f + r11 - r00 - r22;
        if (d > 1e-12f) {
            float k = sqrtf(d) * 2.0f;
            r[3] = (r02 - r20) / k;
            r[0] = (r01 + r10) / k;
            r[1] = 0.25f * k;
            r[2] = (r12 + r21) / k;
        }
    } else {
        float d = 1.0f + r22 - r00 - r11;
        if (d > 1e-12f) {
            float k = sqrtf(d) * 2.0f;
            r[3] = (r10 - r01) / k;
            r[0] = (r02 + r20) / k;
            r[1] = (r12 + r21) / k;
            r[2] = 0.25f * k;
        }
    }
    quat_norm(r);
}

/* ---- Little-Endian Helpers & Image Decoding (PNG / JPEG / KTX2 ETC1S) ---- */

static uint16_t rd_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* KTX2 ETC1S (BasisLZ supercompression) decoder for level-0 RGBA8 output. */
typedef struct {
    const uint8_t *next, *end;
    uint32_t hold;
    int held;
    bool overrun;
} ktx2_bits;

typedef struct {
    uint16_t lengths[17];
    uint16_t *symbols;
} ktx2_huff;

typedef struct {
    uint32_t endpoints, selectors, history;
    uint8_t *endpoint; /* 4 bytes each: r5, g5, b5, table */
    uint8_t *selector; /* 4 bytes each: 4 rows of 4x 2-bit picks */
    ktx2_huff prediction, delta, pick, run;
} ktx2_etc1s;

static uint32_t ktx2_take(ktx2_bits *b, int count) {
    while (b->held < count) {
        if (b->next < b->end) b->hold |= (uint32_t)(*b->next++) << b->held;
        else b->overrun = true;
        b->held += 8;
    }
    uint32_t value = b->hold & ((1u << count) - 1u);
    b->hold >>= count;
    b->held -= count;
    return value;
}

static uint32_t ktx2_take_chunks(ktx2_bits *b, int chunk) {
    uint32_t value = 0;
    for (int shift = 0; shift < 32; shift += chunk) {
        uint32_t part = ktx2_take(b, chunk + 1);
        uint32_t bits = part & ((1u << chunk) - 1u);
        if (shift + chunk > 32 && (bits >> (32 - shift)) != 0u) {
            b->overrun = true;
            return 0;
        }
        value |= bits << shift;
        if (!(part >> chunk)) return value;
    }
    b->overrun = true;
    return 0;
}

static bool ktx2_huff_build(ktx2_huff *c, const uint8_t *sizes, uint32_t count) {
    uint32_t at[18] = {0};
    memset(c->lengths, 0, sizeof(c->lengths));
    c->symbols = NULL;
    for (uint32_t i = 0; i < count; i++) {
        if (sizes[i] > 16) return false;
        c->lengths[sizes[i]]++;
    }
    c->lengths[0] = 0;
    /* Reject over-subscribed canonical Huffman trees (Kraft sum > 1). */
    uint32_t avail = 1u;
    for (int length = 1; length <= 16; length++) {
        avail <<= 1;
        if (c->lengths[length] > avail) return false;
        avail -= c->lengths[length];
        at[length + 1] = at[length] + c->lengths[length];
    }
    c->symbols = (uint16_t *)malloc((size_t)(at[17] + 1u) * sizeof(uint16_t));
    if (!c->symbols) return false;
    for (uint32_t i = 0; i < count; i++) {
        if (sizes[i]) c->symbols[at[sizes[i]]++] = (uint16_t)i;
    }
    return true;
}

static int ktx2_huff_next(ktx2_bits *b, const ktx2_huff *c) {
    int code = 0, first = 0, index = 0;
    for (int length = 1; length <= 16; length++) {
        if (!b->held) {
            if (b->next < b->end) b->hold = *b->next++;
            else {
                b->overrun = true;
                return -1;
            }
            b->held = 8;
        }
        code |= (int)(b->hold & 1u);
        b->hold >>= 1;
        b->held--;
        int count = c->lengths[length];
        if (code - count < first) return (int)c->symbols[index + code - first];
        index += count;
        first = (first + count) << 1;
        code <<= 1;
    }
    return -1;
}

static bool ktx2_huff_read(ktx2_bits *b, ktx2_huff *c) {
    static const uint8_t order[21] = {17, 18, 19, 20, 0, 8, 7, 9, 6, 10, 5,
                                      11, 4, 12, 3, 13, 2, 14, 1, 15, 16};
    uint8_t short_sizes[21] = {0};
    ktx2_huff lengths = {0};
    memset(c, 0, sizeof(*c));
    uint32_t count = ktx2_take(b, 14);
    if (count == 0) return true;
    uint32_t used = ktx2_take(b, 5);
    if (used < 1 || used > 21) return false;
    for (uint32_t i = 0; i < used; i++) short_sizes[order[i]] = (uint8_t)ktx2_take(b, 3);
    uint8_t *sizes = (uint8_t *)malloc(count);
    if (!sizes || !ktx2_huff_build(&lengths, short_sizes, 21)) {
        free(lengths.symbols);
        free(sizes);
        return false;
    }
    uint32_t at = 0;
    bool ok = true;
    while (at < count && ok) {
        int sym = ktx2_huff_next(b, &lengths);
        uint32_t run = 0;
        uint8_t sz = 0;
        if (sym < 0) {
            ok = false;
        } else if (sym <= 16) {
            sizes[at++] = (uint8_t)sym;
        } else {
            if (sym == 17) run = ktx2_take(b, 3) + 3u;
            else if (sym == 18) run = ktx2_take(b, 7) + 11u;
            else {
                run = sym == 19 ? ktx2_take(b, 2) + 3u : ktx2_take(b, 7) + 7u;
                sz = at ? sizes[at - 1] : 0;
                if (!sz) ok = false;
            }
            if (ok && run > count - at) ok = false;
            else if (ok) {
                memset(sizes + at, sz, run);
                at += run;
            }
        }
    }
    if (ok && b->overrun) ok = false;
    if (ok) ok = ktx2_huff_build(c, sizes, count);
    free(lengths.symbols);
    free(sizes);
    return ok;
}

static bool ktx2_read_endpoints(ktx2_etc1s *t, const uint8_t *data, size_t size) {
    ktx2_bits b = {data, data + size, 0, 0, false};
    ktx2_huff color[3] = {0}, table = {0};
    bool ok = ktx2_huff_read(&b, &color[0]) && ktx2_huff_read(&b, &color[1]) &&
              ktx2_huff_read(&b, &color[2]) && ktx2_huff_read(&b, &table);
    if (ok) {
        uint32_t gray = ktx2_take(&b, 1);
        int prev[3] = {16, 16, 16}, prev_tbl = 0;
        for (uint32_t i = 0; i < t->endpoints; i++) {
            uint8_t *e = t->endpoint + (size_t)i * 4;
            int step = ktx2_huff_next(&b, &table);
            if (step < 0) { ok = false; break; }
            prev_tbl = (prev_tbl + step) & 7;
            e[3] = (uint8_t)prev_tbl;
            for (int c = 0; c < (gray ? 1 : 3); c++) {
                int last = prev[c];
                step = ktx2_huff_next(&b, &color[last <= 9 ? 0 : last <= 21 ? 1 : 2]);
                if (step < 0) { ok = false; break; }
                prev[c] = (last + step) & 31;
                e[c] = (uint8_t)prev[c];
            }
            if (!ok) break;
            if (gray) e[1] = e[2] = e[0];
        }
    }
    if (b.overrun) ok = false;
    for (int c = 0; c < 3; c++) free(color[c].symbols);
    free(table.symbols);
    return ok;
}

static bool ktx2_read_selectors(ktx2_etc1s *t, const uint8_t *data, size_t size) {
    ktx2_bits b = {data, data + size, 0, 0, false};
    ktx2_huff change = {0};
    if (ktx2_take(&b, 1) || ktx2_take(&b, 1)) return false;
    uint32_t raw = ktx2_take(&b, 1);
    bool ok = !b.overrun && (raw || ktx2_huff_read(&b, &change));
    uint8_t prev[4] = {0, 0, 0, 0};
    for (uint32_t i = 0; ok && i < t->selectors; i++) {
        for (int row = 0; row < 4; row++) {
            int picks;
            if (raw || i == 0) {
                picks = (int)ktx2_take(&b, 8);
                if (b.overrun) { ok = false; break; }
            } else {
                picks = ktx2_huff_next(&b, &change);
                if (picks < 0) { ok = false; break; }
                picks ^= prev[row];
            }
            prev[row] = (uint8_t)picks;
            t->selector[(size_t)i * 4 + (size_t)row] = (uint8_t)picks;
        }
    }
    if (b.overrun) ok = false;
    free(change.symbols);
    return ok;
}

static bool ktx2_read_tables(ktx2_etc1s *t, const uint8_t *data, size_t size) {
    ktx2_bits b = {data, data + size, 0, 0, false};
    if (!ktx2_huff_read(&b, &t->prediction) || !ktx2_huff_read(&b, &t->delta) ||
        !ktx2_huff_read(&b, &t->pick) || !ktx2_huff_read(&b, &t->run)) {
        return false;
    }
    t->history = ktx2_take(&b, 13);
    return !b.overrun && t->history > 0;
}

static bool ktx2_decode_level(const ktx2_etc1s *t, const uint8_t *data, size_t size,
                              uint32_t width, uint32_t height, uint8_t *out, bool is_alpha) {
    static const int16_t brightness[8][4] = {
        {-8, -2, 2, 8},     {-17, -5, 5, 17},   {-29, -9, 9, 29},    {-42, -13, 13, 42},
        {-60, -18, 18, 60}, {-80, -24, 24, 80}, {-106, -33, 33, 106}, {-183, -47, 47, 183}};
    ktx2_bits b = {data, data + size, 0, 0, false};
    uint32_t across = (width + 3u) >> 2, down = (height + 3u) >> 2;
    uint32_t total_blocks = across * down;
    uint16_t *rows = (uint16_t *)calloc((size_t)across * 2u, sizeof(uint16_t));
    uint8_t *lower = (uint8_t *)calloc(across, 1);
    uint32_t *recent = (uint32_t *)calloc(t->history, sizeof(uint32_t));
    uint32_t newest = t->history >> 1;
    uint32_t pred = 0, last_pred = 0, pred_rep = 0, sel_rep = 0, last_ep = 0, done = 0;

    for (uint32_t by = 0; rows && lower && recent && by < down && done == by * across; by++) {
        uint16_t *row = rows + (by & 1u) * across;
        uint16_t *above = rows + (~by & 1u) * across;
        for (uint32_t bx = 0; bx < across; bx++) {
            if (!(bx & 1u)) {
                if (by & 1u) {
                    pred = lower[bx];
                } else {
                    if (pred_rep) {
                        pred_rep--;
                        pred = last_pred;
                    } else {
                        int p = ktx2_huff_next(&b, &t->prediction);
                        if (p < 0 || p > 256) break;
                        if (p == 256) {
                            uint32_t extra = ktx2_take_chunks(&b, 4);
                            if (b.overrun || extra > total_blocks) break;
                            pred_rep = extra + 2u;
                            pred = last_pred;
                        } else {
                            pred = (uint32_t)p;
                            last_pred = pred;
                        }
                    }
                    lower[bx] = (uint8_t)(pred >> 4);
                }
            }
            uint32_t from = pred & 3u, ep = 0, sel = 0;
            pred >>= 2;
            if ((from == 0 && !bx) || (from == 1 && !by) || (from == 2 && (!bx || !by))) break;
            if (from == 0) ep = last_ep;
            else if (from == 1) ep = above[bx];
            else if (from == 2) ep = above[bx - 1];
            else {
                int d = ktx2_huff_next(&b, &t->delta);
                if (d < 0) break;
                ep = last_ep + (uint32_t)d;
                if (ep >= t->endpoints) ep -= t->endpoints;
            }
            if (ep >= t->endpoints) break;
            row[bx] = (uint16_t)ep;
            last_ep = ep;

            uint32_t sym = t->selectors;
            if (sel_rep) {
                sel_rep--;
            } else {
                int s = ktx2_huff_next(&b, &t->pick);
                if (s < 0) break;
                sym = (uint32_t)s;
                if (sym == t->selectors + t->history) {
                    int run = ktx2_huff_next(&b, &t->run);
                    if (run < 0 || run > 63) break;
                    uint32_t extra = run == 63 ? ktx2_take_chunks(&b, 7) : (uint32_t)run;
                    if (b.overrun || extra > total_blocks) break;
                    sel_rep = extra + 2u;
                    if (sel_rep > total_blocks) break;
                    sym = t->selectors;
                }
            }
            if (sym >= t->selectors) {
                uint32_t place = sym - t->selectors;
                if (place >= t->history) break;
                sel = recent[place];
                if (place) {
                    recent[place] = recent[place >> 1];
                    recent[place >> 1] = sel;
                }
            } else {
                sel = sym;
                recent[newest++] = sel;
                if (newest == t->history) newest = t->history >> 1;
            }
            if (sel >= t->selectors) break;

            const uint8_t *e = t->endpoint + (size_t)ep * 4;
            const uint8_t *picks = t->selector + (size_t)sel * 4;
            uint8_t colors[4][3];
            for (int i = 0; i < 4; i++) {
                for (int c = 0; c < 3; c++) {
                    int lvl = ((int)e[c] << 3 | (int)e[c] >> 2) + brightness[e[3]][i];
                    if (lvl < 0) lvl = 0;
                    else if (lvl > 255) lvl = 255;
                    colors[i][c] = (uint8_t)lvl;
                }
            }
            for (uint32_t y = 0; y < 4 && by * 4 + y < height; y++) {
                uint8_t *dst = out + ((size_t)(by * 4 + y) * width + (size_t)(bx * 4)) * 4u;
                uint8_t prow = picks[y];
                for (uint32_t x = 0; x < 4 && bx * 4 + x < width; x++) {
                    const uint8_t *rgb = colors[(prow >> (2u * x)) & 3u];
                    if (is_alpha) {
                        dst[3] = rgb[1];
                    } else {
                        dst[0] = rgb[0];
                        dst[1] = rgb[1];
                        dst[2] = rgb[2];
                        dst[3] = 255;
                    }
                    dst += 4;
                }
            }
            done++;
        }
    }
    free(recent);
    free(lower);
    free(rows);
    return !b.overrun && done == total_blocks;
}

static bool ktx2_inside(size_t off, size_t length, size_t total) {
    return off <= total && length <= total - off;
}

static uint8_t *decode_ktx2_mem(const uint8_t *data, size_t len, uint32_t *w, uint32_t *h) {
    if (len < 104) return NULL;
    /* Only vkFormat == 0 with BasisLZ (ETC1S, supercompression == 1) flat 2D textures. */
    if (rd_le32(data + 12) != 0u || rd_le32(data + 44) != 1u) return NULL;
    uint32_t width = rd_le32(data + 20), height = rd_le32(data + 24);
    uint32_t levels = rd_le32(data + 40);
    if (rd_le32(data + 28) != 0u || rd_le32(data + 32) > 1u || rd_le32(data + 36) != 1u) return NULL;
    if (width < 1 || height < 1 || width > 4096 || height > 4096) return NULL;
    if (levels < 1) levels = 1;
    if (levels > 14) return NULL;

    uint32_t shared = rd_le32(data + 64), shared_size = rd_le32(data + 72);
    size_t records = 20u + 20u * (size_t)levels;
    if (rd_le32(data + 68) != 0u || rd_le32(data + 76) != 0u ||
        !ktx2_inside(shared, shared_size, len) ||
        !ktx2_inside(80u, 24u * (size_t)levels, len) || shared_size < records) {
        return NULL;
    }

    const uint8_t *header = data + shared, *books = header + records;
    ktx2_etc1s t = {0};
    t.endpoints = rd_le16(header);
    t.selectors = rd_le16(header + 2);
    uint32_t ep_size = rd_le32(header + 4), sel_size = rd_le32(header + 8);
    uint32_t tbl_size = rd_le32(header + 12);
    size_t left = (size_t)shared_size - records;
    if (!t.endpoints || !t.selectors ||
        !ktx2_inside(0, ep_size, left) ||
        !ktx2_inside(ep_size, sel_size, left) ||
        !ktx2_inside((size_t)ep_size + sel_size, tbl_size, left)) {
        return NULL;
    }

    const uint8_t *lvl0_idx = data + 80, *lvl0_rec = header + 20;
    uint32_t at = rd_le32(lvl0_idx), lvl_len = rd_le32(lvl0_idx + 8);
    uint32_t color_off = rd_le32(lvl0_rec + 4), color_size = rd_le32(lvl0_rec + 8);
    uint32_t alpha_off = rd_le32(lvl0_rec + 12), alpha_size = rd_le32(lvl0_rec + 16);
    if (rd_le32(lvl0_idx + 4) != 0u || rd_le32(lvl0_idx + 12) != 0u ||
        !ktx2_inside(at, lvl_len, len) || !ktx2_inside(color_off, color_size, lvl_len) ||
        (alpha_size > 0 && !ktx2_inside(alpha_off, alpha_size, lvl_len))) {
        return NULL;
    }

    t.endpoint = (uint8_t *)malloc((size_t)t.endpoints * 4u);
    t.selector = (uint8_t *)malloc((size_t)t.selectors * 4u);
    uint8_t *rgba = (uint8_t *)malloc((size_t)width * (size_t)height * 4u);
    bool ok = t.endpoint && t.selector && rgba &&
              ktx2_read_endpoints(&t, books, ep_size) &&
              ktx2_read_selectors(&t, books + ep_size, sel_size) &&
              ktx2_read_tables(&t, books + ep_size + sel_size, tbl_size) &&
              ktx2_decode_level(&t, data + at + color_off, color_size, width, height, rgba, false) &&
              (alpha_size == 0 ||
               ktx2_decode_level(&t, data + at + alpha_off, alpha_size, width, height, rgba, true));

    free(t.prediction.symbols);
    free(t.delta.symbols);
    free(t.pick.symbols);
    free(t.run.symbols);
    free(t.selector);
    free(t.endpoint);
    if (!ok) {
        free(rgba);
        return NULL;
    }
    *w = width;
    *h = height;
    return rgba;
}

uint8_t *r2_decode_image_mem(const uint8_t *data, size_t len, uint32_t *w, uint32_t *h) {
    static const uint8_t ktx2_magic[12] = {0xab, 'K', 'T', 'X', ' ', '2', '0', 0xbb, '\r', '\n', 0x1a, '\n'};
    if (!data || len == 0 || len > 64u * 1024u * 1024u) return NULL;
    if (len >= 12 && memcmp(data, ktx2_magic, sizeof(ktx2_magic)) == 0) {
        return decode_ktx2_mem(data, len, w, h);
    }
    int iw = 0, ih = 0, ch = 0;
    stbi_uc *px = stbi_load_from_memory(data, (int)len, &iw, &ih, &ch, 4);
    if (!px || iw <= 0 || ih <= 0 || iw > 8192 || ih > 8192) {
        if (px) stbi_image_free(px);
        return NULL;
    }
    *w = (uint32_t)iw;
    *h = (uint32_t)ih;
    return (uint8_t *)px;
}

/* ---- WAV Decoding & Resampling to 48 kHz Stereo int16 ---- */

static float wav_sample_f(const uint8_t *src, uint32_t frame, uint16_t ch, uint16_t channels,
                          uint16_t fmt, uint16_t bits) {
    size_t idx = (size_t)frame * channels + (ch < channels ? ch : 0);
    if (fmt == 1 && bits == 8) {
        return ((int)src[idx] - 128) / 128.0f;
    }
    if (fmt == 1 && bits == 16) {
        int16_t s = (int16_t)rd_le16(src + idx * 2);
        return (float)s / 32768.0f;
    }
    if (fmt == 3 && bits == 32) {
        float f;
        memcpy(&f, src + idx * 4, 4);
        return f;
    }
    return 0.0f;
}

int16_t *r2_decode_wav_mem(const uint8_t *data, size_t len, uint32_t *out_frames) {
    if (!data || len < 44) return NULL;
    if (memcmp(data, "RIFF", 4) != 0 || memcmp(data + 8, "WAVE", 4) != 0) return NULL;

    uint16_t fmt = 0, channels = 0, bits = 0;
    uint32_t rate = 0;
    const uint8_t *pcm_data = NULL;
    uint32_t pcm_size = 0;

    size_t pos = 12;
    while (pos + 8 <= len) {
        const uint8_t *id = data + pos;
        uint32_t csz = rd_le32(data + pos + 4);
        pos += 8;
        if (csz > len - pos) break;
        if (memcmp(id, "fmt ", 4) == 0 && csz >= 16) {
            fmt = rd_le16(data + pos + 0);
            channels = rd_le16(data + pos + 2);
            rate = rd_le32(data + pos + 4);
            bits = rd_le16(data + pos + 14);
        } else if (memcmp(id, "data", 4) == 0) {
            pcm_data = data + pos;
            pcm_size = csz;
        }
        pos += csz;
        if ((csz & 1u) && pos < len) pos++;
    }

    if (!pcm_data || pcm_size == 0 || (channels != 1 && channels != 2) ||
        rate < 4000 || rate > 192000) return NULL;
    if (!((fmt == 1 && (bits == 8 || bits == 16)) || (fmt == 3 && bits == 32))) return NULL;

    uint32_t bytes_per_frame = (uint32_t)channels * (bits / 8u);
    uint32_t in_frames = pcm_size / bytes_per_frame;
    if (in_frames == 0) return NULL;

    uint64_t out_n64 = ((uint64_t)in_frames * 48000ull + rate / 2u) / rate;
    if (out_n64 == 0 || out_n64 > 48000ull * 300ull) return NULL;
    uint32_t out_n = (uint32_t)out_n64;
    int16_t *out = (int16_t *)malloc((size_t)out_n * 2 * sizeof(int16_t));
    if (!out) return NULL;

    double step = (double)rate / 48000.0;
    for (uint32_t i = 0; i < out_n; i++) {
        double src_pos = (double)i * step;
        uint32_t f0 = (uint32_t)src_pos;
        if (f0 >= in_frames) f0 = in_frames - 1;
        uint32_t f1 = f0 + 1 < in_frames ? f0 + 1 : f0;
        float frac = (float)(src_pos - (double)f0);
        for (uint16_t ch = 0; ch < 2; ch++) {
            float s0 = wav_sample_f(pcm_data, f0, ch, channels, fmt, bits);
            float s1 = wav_sample_f(pcm_data, f1, ch, channels, fmt, bits);
            float v = s0 + (s1 - s0) * frac;
            if (isnan(v)) v = 0.0f;
            if (v > 1.0f) v = 1.0f;
            if (v < -1.0f) v = -1.0f;
            out[i * 2 + ch] = (int16_t)(v * 32767.0f);
        }
    }
    *out_frames = out_n;
    return out;
}

/* ---- GLB (glTF 2.0 Binary) Loader ---- */

static bool j_int(const r2_map *m, const char *k, int32_t *out) {
    r2_val v;
    if (!r2_map_get_cstr(m, k, &v)) return false;
    if (v.type == R2_INT) { *out = v.i; return true; }
    if (v.type == R2_FLOAT) { *out = (int32_t)v.f; return true; }
    return false;
}

static bool j_bool(const r2_map *m, const char *k, bool *out) {
    r2_val v;
    if (!r2_map_get_cstr(m, k, &v) || v.type != R2_BOOL) return false;
    *out = v.i != 0;
    return true;
}

static const r2_str *j_str(const r2_map *m, const char *k) {
    r2_val v;
    if (!r2_map_get_cstr(m, k, &v) || v.type != R2_STR) return NULL;
    return (const r2_str *)v.obj;
}

static const r2_list *j_list(const r2_map *m, const char *k) {
    r2_val v;
    if (!r2_map_get_cstr(m, k, &v) || v.type != R2_LIST) return NULL;
    return (const r2_list *)v.obj;
}

static const r2_map *j_map(const r2_map *m, const char *k) {
    r2_val v;
    if (!r2_map_get_cstr(m, k, &v) || v.type != R2_MAP) return NULL;
    return (const r2_map *)v.obj;
}

static float val_num(r2_val v) {
    return v.type == R2_FLOAT ? v.f : v.type == R2_INT ? (float)v.i : 0.0f;
}

typedef struct {
    const uint8_t *base;
    uint32_t count;
    uint32_t stride;
    int32_t comp_type;
    int comps;
    bool normalized;
} gltf_acc_t;

static int acc_type_comps(const r2_str *t) {
    if (!t) return 0;
    if (strcmp(t->data, "SCALAR") == 0) return 1;
    if (strcmp(t->data, "VEC2") == 0) return 2;
    if (strcmp(t->data, "VEC3") == 0) return 3;
    if (strcmp(t->data, "VEC4") == 0) return 4;
    if (strcmp(t->data, "MAT4") == 0) return 16;
    return 0;
}

static uint32_t comp_byte_size(int32_t ct) {
    switch (ct) {
        case 5120: case 5121: return 1;
        case 5122: case 5123: return 2;
        case 5125: case 5126: return 4;
        default: return 0;
    }
}

static bool gltf_get_accessor(const r2_map *root, const uint8_t *bin, size_t bin_len,
                              int32_t acc_idx, gltf_acc_t *out) {
    const r2_list *accs = j_list(root, "accessors");
    const r2_list *bvs = j_list(root, "bufferViews");
    if (!accs || !bvs || acc_idx < 0 || (uint32_t)acc_idx >= accs->len) return false;
    if (accs->items[acc_idx].type != R2_MAP) return false;
    const r2_map *acc = (const r2_map *)accs->items[acc_idx].obj;

    int32_t bv_idx = -1, comp_type = 0, count = 0, acc_off = 0;
    if (!j_int(acc, "bufferView", &bv_idx) || !j_int(acc, "componentType", &comp_type) ||
        !j_int(acc, "count", &count) || count <= 0) return false;
    (void)j_int(acc, "byteOffset", &acc_off);
    bool norm = false;
    (void)j_bool(acc, "normalized", &norm);
    int comps = acc_type_comps(j_str(acc, "type"));
    uint32_t csz = comp_byte_size(comp_type);
    if (comps == 0 || csz == 0 || bv_idx < 0 || (uint32_t)bv_idx >= bvs->len) return false;
    if (bvs->items[bv_idx].type != R2_MAP) return false;
    const r2_map *bv = (const r2_map *)bvs->items[bv_idx].obj;

    int32_t bv_off = 0, bv_len = 0, bv_stride = 0;
    (void)j_int(bv, "byteOffset", &bv_off);
    if (!j_int(bv, "byteLength", &bv_len) || bv_off < 0 || acc_off < 0 || bv_len <= 0) return false;
    (void)j_int(bv, "byteStride", &bv_stride);

    uint32_t elem_bytes = (uint32_t)comps * csz;
    uint32_t stride = bv_stride > 0 ? (uint32_t)bv_stride : elem_bytes;
    if (stride < elem_bytes || count > 1000000) return false;
    uint64_t need = (uint64_t)(uint32_t)(count - 1) * (uint64_t)stride + (uint64_t)elem_bytes;
    uint64_t bv_end = (uint64_t)bv_off + (uint64_t)bv_len;
    uint64_t acc_end = (uint64_t)acc_off + need;
    if (!bin || bv_end > (uint64_t)bin_len || acc_end > (uint64_t)bv_len) return false;
    size_t start = (size_t)bv_off + (size_t)acc_off;

    out->base = bin + start;
    out->count = (uint32_t)count;
    out->stride = stride;
    out->comp_type = comp_type;
    out->comps = comps;
    out->normalized = norm;
    return true;
}

static float acc_read_f(const gltf_acc_t *a, uint32_t idx, int c) {
    const uint8_t *p = a->base + (size_t)idx * a->stride + (size_t)c * comp_byte_size(a->comp_type);
    switch (a->comp_type) {
        case 5126: { float f; memcpy(&f, p, 4); return f; }
        case 5121: return a->normalized ? (float)p[0] / 255.0f : (float)p[0];
        case 5120: {
            int8_t v = (int8_t)p[0];
            if (!a->normalized) return (float)v;
            float f = (float)v / 127.0f;
            return f < -1.0f ? -1.0f : f;
        }
        case 5123: {
            uint16_t v = rd_le16(p);
            return a->normalized ? (float)v / 65535.0f : (float)v;
        }
        case 5122: {
            int16_t v = (int16_t)rd_le16(p);
            if (!a->normalized) return (float)v;
            float f = (float)v / 32767.0f;
            return f < -1.0f ? -1.0f : f;
        }
        case 5125: return (float)rd_le32(p);
        default: return 0.0f;
    }
}

static uint32_t acc_read_u32(const gltf_acc_t *a, uint32_t idx, int c) {
    const uint8_t *p = a->base + (size_t)idx * a->stride + (size_t)c * comp_byte_size(a->comp_type);
    switch (a->comp_type) {
        case 5121: return p[0];
        case 5123: return rd_le16(p);
        case 5125: return rd_le32(p);
        default: return 0;
    }
}

static void build_topo_order(r2_model *m) {
    if (m->node_count == 0) return;
    m->topo_order = (uint32_t *)malloc(m->node_count * sizeof(uint32_t));
    uint8_t *visited = (uint8_t *)calloc(m->node_count, 1);
    if (!m->topo_order || !visited) {
        free(visited);
        return;
    }
    uint32_t out = 0;
    /* Emit nodes whose parent is already emitted (handles arbitrary parent ordering). */
    for (uint32_t pass = 0; pass < m->node_count && out < m->node_count; pass++) {
        bool progress = false;
        for (uint32_t i = 0; i < m->node_count; i++) {
            if (visited[i]) continue;
            int32_t p = m->nodes[i].parent;
            if (p < 0 || (uint32_t)p >= m->node_count || visited[p]) {
                visited[i] = 1;
                m->topo_order[out++] = i;
                progress = true;
            }
        }
        if (!progress) break;
    }
    for (uint32_t i = 0; i < m->node_count; i++) {
        if (!visited[i]) {
            m->nodes[i].parent = -1; /* break parent cycle so world_mat is never read uninitialized */
            m->topo_order[out++] = i;
        }
    }
    free(visited);
}

static void resolve_relative_uri(const char *glb_path, const char *uri, char *out, size_t cap) {
    char tmp[600];
    bool abs_in = uri[0] == '/';
    int n;
    if (abs_in) {
        n = snprintf(tmp, sizeof(tmp), "%s", uri);
    } else {
        const char *slash = strrchr(glb_path, '/');
        if (!slash) {
            n = snprintf(tmp, sizeof(tmp), "/%s", uri);
        } else {
            size_t dir_len = (size_t)(slash - glb_path);
            abs_in = glb_path[0] == '/';
            if (abs_in) {
                n = snprintf(tmp, sizeof(tmp), "%.*s/%s", (int)dir_len, glb_path, uri);
            } else {
                n = snprintf(tmp, sizeof(tmp), "/%.*s/%s", (int)dir_len, glb_path, uri);
            }
        }
    }
    if (n < 0 || (size_t)n >= sizeof(tmp)) {
        out[0] = '\0';
        return;
    }
    r2_normalize_path(tmp);
    const char *src = abs_in ? tmp : (tmp[0] == '/' ? tmp + 1 : tmp);
    if (strlen(src) >= cap) {
        out[0] = '\0';
        return;
    }
    strcpy(out, src);
}

static void compute_flat_normals(r2_prim *pr) {
    for (uint32_t i = 0; i < pr->vert_count; i++) {
        pr->verts[i].norm[0] = pr->verts[i].norm[1] = pr->verts[i].norm[2] = 0.0f;
    }
    for (uint32_t i = 0; i + 2 < pr->index_count; i += 3) {
        uint32_t i0 = pr->indices[i], i1 = pr->indices[i + 1], i2 = pr->indices[i + 2];
        if (i0 >= pr->vert_count || i1 >= pr->vert_count || i2 >= pr->vert_count) continue;
        const float *p0 = pr->verts[i0].pos, *p1 = pr->verts[i1].pos, *p2 = pr->verts[i2].pos;
        float e1[3] = {p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2]};
        float e2[3] = {p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2]};
        float n[3] = {
            e1[1] * e2[2] - e1[2] * e2[1],
            e1[2] * e2[0] - e1[0] * e2[2],
            e1[0] * e2[1] - e1[1] * e2[0],
        };
        uint32_t ids[3] = {i0, i1, i2};
        for (int k = 0; k < 3; k++) {
            pr->verts[ids[k]].norm[0] += n[0];
            pr->verts[ids[k]].norm[1] += n[1];
            pr->verts[ids[k]].norm[2] += n[2];
        }
    }
    for (uint32_t i = 0; i < pr->vert_count; i++) {
        float *n = pr->verts[i].norm;
        float len = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        if (len > 1e-8f) {
            n[0] /= len; n[1] /= len; n[2] /= len;
        } else {
            n[0] = 0.0f; n[1] = 1.0f; n[2] = 0.0f;
        }
    }
}

void r2_model_free(r2_model *m) {
    if (!m) return;
    for (uint32_t i = 0; i < m->mesh_count; i++) {
        for (uint32_t p = 0; p < m->meshes[i].prim_count; p++) {
            free(m->meshes[i].prims[p].verts);
            free(m->meshes[i].prims[p].indices);
            free(m->meshes[i].prims[p].bone_map);
        }
        free(m->meshes[i].prims);
    }
    free(m->meshes);
    free(m->materials);
    for (uint32_t i = 0; i < m->image_count; i++) {
        if (m->images[i].rgba) stbi_image_free(m->images[i].rgba);
    }
    free(m->images);
    for (uint32_t i = 0; i < m->node_count; i++) free(m->nodes[i].name);
    free(m->nodes);
    free(m->topo_order);
    for (uint32_t i = 0; i < m->skin_count; i++) {
        free(m->skins[i].joints);
        free(m->skins[i].inv_bind);
    }
    free(m->skins);
    for (uint32_t i = 0; i < m->clip_count; i++) {
        free(m->clips[i].name);
        for (uint32_t c = 0; c < m->clips[i].channel_count; c++) {
            free(m->clips[i].channels[c].times);
            free(m->clips[i].channels[c].values);
        }
        free(m->clips[i].channels);
    }
    free(m->clips);
    free(m);
}

r2_model *r2_load_glb(r2_vm *vm, const char *path) {
    size_t file_len = 0;
    uint8_t *file_buf = r2_read_asset_or_file(vm, path, &file_len);
    if (!file_buf) return NULL;
    if (file_len < 20 || rd_le32(file_buf) != 0x46546C67u || rd_le32(file_buf + 4) != 2u) {
        free(file_buf);
        return NULL;
    }

    const uint8_t *json_chunk = NULL, *bin_chunk = NULL;
    size_t json_len = 0, bin_len = 0;
    size_t pos = 12;
    while (pos + 8 <= file_len) {
        uint32_t clen = rd_le32(file_buf + pos);
        uint32_t ctype = rd_le32(file_buf + pos + 4);
        pos += 8;
        if (clen > file_len - pos) break;
        if (ctype == 0x4E4F534Au && !json_chunk) {
            json_chunk = file_buf + pos;
            json_len = clen;
        } else if (ctype == 0x004E4942u && !bin_chunk) {
            bin_chunk = file_buf + pos;
            bin_len = clen;
        }
        pos += clen;
    }
    if (!json_chunk || json_len == 0) {
        free(file_buf);
        return NULL;
    }

    r2_val root_val = R2_VNIL();
    vm->gc_paused++;
    bool parsed = r2_json_parse_str(vm, (const char *)json_chunk, json_len, &root_val);
    if (!parsed || root_val.type != R2_MAP) {
        vm->gc_paused--;
        free(file_buf);
        return NULL;
    }
    const r2_map *root = (const r2_map *)root_val.obj;

    r2_model *m = (r2_model *)calloc(1, sizeof(r2_model));
    if (!m) { vm->gc_paused--; free(file_buf); return NULL; }

    /* 1. Images (embedded bufferView OR external URI). */
    const r2_list *j_imgs = j_list(root, "images");
    const r2_list *j_bvs = j_list(root, "bufferViews");
    if (j_imgs && j_imgs->len > 0) {
        m->images = (r2_model_image *)calloc(j_imgs->len, sizeof(r2_model_image));
        if (m->images) m->image_count = j_imgs->len;
        for (uint32_t i = 0; i < m->image_count; i++) {
            if (j_imgs->items[i].type != R2_MAP) continue;
            const r2_map *im = (const r2_map *)j_imgs->items[i].obj;
            int32_t bv_idx = -1;
            const r2_str *uri = j_str(im, "uri");
            if (j_int(im, "bufferView", &bv_idx) && j_bvs && bv_idx >= 0 &&
                (uint32_t)bv_idx < j_bvs->len && j_bvs->items[bv_idx].type == R2_MAP) {
                const r2_map *bv = (const r2_map *)j_bvs->items[bv_idx].obj;
                int32_t off = 0, blen = 0;
                (void)j_int(bv, "byteOffset", &off);
                if (j_int(bv, "byteLength", &blen) && off >= 0 && blen > 0 &&
                    bin_chunk && (size_t)off <= bin_len && (size_t)blen <= bin_len - (size_t)off) {
                    m->images[i].rgba = r2_decode_image_mem(bin_chunk + off, (size_t)blen,
                                                            &m->images[i].w, &m->images[i].h);
                }
            } else if (uri && uri->len > 0 && strncmp(uri->data, "data:", 5) != 0) {
                char rel[512];
                resolve_relative_uri(path, uri->data, rel, sizeof(rel));
                size_t ext_len = 0;
                uint8_t *ext = rel[0] ? r2_read_asset_or_file(vm, rel, &ext_len) : NULL;
                if (ext) {
                    m->images[i].rgba = r2_decode_image_mem(ext, ext_len,
                                                            &m->images[i].w, &m->images[i].h);
                    free(ext);
                }
            }
        }
    }

    /* 2. Materials (map textures[tex_idx].source -> images[]). */
    const r2_list *j_texs = j_list(root, "textures");
    const r2_list *j_mats = j_list(root, "materials");
    if (j_mats && j_mats->len > 0) {
        m->materials = (r2_material *)calloc(j_mats->len, sizeof(r2_material));
        if (m->materials) m->material_count = j_mats->len;
        for (uint32_t i = 0; i < m->material_count; i++) {
            r2_material *mat = &m->materials[i];
            mat->base_color[0] = mat->base_color[1] = mat->base_color[2] = mat->base_color[3] = 1.0f;
            mat->image_idx = -1;
            if (j_mats->items[i].type != R2_MAP) continue;
            const r2_map *jm = (const r2_map *)j_mats->items[i].obj;
            bool ds = false;
            if (j_bool(jm, "doubleSided", &ds)) mat->double_sided = ds;
            const r2_map *pbr = j_map(jm, "pbrMetallicRoughness");
            if (!pbr) continue;
            const r2_list *bcf = j_list(pbr, "baseColorFactor");
            if (bcf && bcf->len >= 4) {
                for (int k = 0; k < 4; k++) mat->base_color[k] = val_num(bcf->items[k]);
            }
            const r2_map *bct = j_map(pbr, "baseColorTexture");
            int32_t tidx = -1;
            if (bct && j_int(bct, "index", &tidx) && j_texs && tidx >= 0 &&
                (uint32_t)tidx < j_texs->len && j_texs->items[tidx].type == R2_MAP) {
                int32_t src_idx = -1;
                if (j_int((const r2_map *)j_texs->items[tidx].obj, "source", &src_idx) &&
                    src_idx >= 0 && (uint32_t)src_idx < m->image_count) {
                    mat->image_idx = src_idx;
                }
            }
        }
    }

    /* 3. Meshes & Primitives. */
    const r2_list *j_meshes = j_list(root, "meshes");
    if (j_meshes && j_meshes->len > 0) {
        m->meshes = (r2_mesh_data *)calloc(j_meshes->len, sizeof(r2_mesh_data));
        if (m->meshes) m->mesh_count = j_meshes->len;
        for (uint32_t mi = 0; mi < m->mesh_count; mi++) {
            if (j_meshes->items[mi].type != R2_MAP) continue;
            const r2_list *jprims = j_list((const r2_map *)j_meshes->items[mi].obj, "primitives");
            if (!jprims || jprims->len == 0) continue;
            m->meshes[mi].prims = (r2_prim *)calloc(jprims->len, sizeof(r2_prim));
            if (!m->meshes[mi].prims) continue;

            uint32_t p_out = 0;
            for (uint32_t pi = 0; pi < jprims->len; pi++) {
                if (jprims->items[pi].type != R2_MAP) continue;
                const r2_map *jp = (const r2_map *)jprims->items[pi].obj;
                int32_t mode = 4;
                (void)j_int(jp, "mode", &mode);
                if (mode != 4) continue; /* triangles only */
                const r2_map *attrs = j_map(jp, "attributes");
                if (!attrs) continue;

                int32_t pos_id = -1, norm_id = -1, uv_id = -1, col_id = -1, jnt_id = -1, wgt_id = -1;
                if (!j_int(attrs, "POSITION", &pos_id)) continue;
                gltf_acc_t a_pos, a_norm, a_uv, a_col, a_jnt, a_wgt;
                if (!gltf_get_accessor(root, bin_chunk, bin_len, pos_id, &a_pos) || a_pos.comps != 3)
                    continue;
                bool has_norm = j_int(attrs, "NORMAL", &norm_id) &&
                                gltf_get_accessor(root, bin_chunk, bin_len, norm_id, &a_norm) &&
                                a_norm.comps == 3 && a_norm.count == a_pos.count;
                bool has_uv = j_int(attrs, "TEXCOORD_0", &uv_id) &&
                              gltf_get_accessor(root, bin_chunk, bin_len, uv_id, &a_uv) &&
                              a_uv.comps == 2 && a_uv.count == a_pos.count;
                bool has_col = j_int(attrs, "COLOR_0", &col_id) &&
                               gltf_get_accessor(root, bin_chunk, bin_len, col_id, &a_col) &&
                               (a_col.comps == 3 || a_col.comps == 4) && a_col.count == a_pos.count;
                bool has_skin = j_int(attrs, "JOINTS_0", &jnt_id) && j_int(attrs, "WEIGHTS_0", &wgt_id) &&
                                gltf_get_accessor(root, bin_chunk, bin_len, jnt_id, &a_jnt) &&
                                gltf_get_accessor(root, bin_chunk, bin_len, wgt_id, &a_wgt) &&
                                a_jnt.comps == 4 && a_wgt.comps == 4 &&
                                a_jnt.count == a_pos.count && a_wgt.count == a_pos.count;

                r2_prim *pr = &m->meshes[mi].prims[p_out];
                pr->material_idx = -1;
                (void)j_int(jp, "material", &pr->material_idx);
                if (pr->material_idx < 0 || pr->material_idx >= (int32_t)m->material_count) {
                    pr->material_idx = -1;
                }
                pr->skinned = has_skin;
                pr->vert_count = a_pos.count;
                pr->verts = (r2_vertex *)calloc(pr->vert_count, sizeof(r2_vertex));
                if (!pr->verts) continue;

                pr->bounds_min[0] = pr->bounds_min[1] = pr->bounds_min[2] = 1e30f;
                pr->bounds_max[0] = pr->bounds_max[1] = pr->bounds_max[2] = -1e30f;
                for (uint32_t v = 0; v < pr->vert_count; v++) {
                    r2_vertex *dst = &pr->verts[v];
                    for (int k = 0; k < 3; k++) {
                        dst->pos[k] = acc_read_f(&a_pos, v, k);
                        if (dst->pos[k] < pr->bounds_min[k]) pr->bounds_min[k] = dst->pos[k];
                        if (dst->pos[k] > pr->bounds_max[k]) pr->bounds_max[k] = dst->pos[k];
                    }
                    if (has_norm) {
                        for (int k = 0; k < 3; k++) dst->norm[k] = acc_read_f(&a_norm, v, k);
                    }
                    if (has_uv) {
                        dst->uv[0] = acc_read_f(&a_uv, v, 0);
                        dst->uv[1] = acc_read_f(&a_uv, v, 1);
                    }
                    if (has_col) {
                        dst->color[0] = acc_read_f(&a_col, v, 0);
                        dst->color[1] = acc_read_f(&a_col, v, 1);
                        dst->color[2] = acc_read_f(&a_col, v, 2);
                        dst->color[3] = a_col.comps == 4 ? acc_read_f(&a_col, v, 3) : 1.0f;
                    } else {
                        dst->color[0] = dst->color[1] = dst->color[2] = dst->color[3] = 1.0f;
                    }
                    if (has_skin) {
                        float wsum = 0.0f;
                        for (int k = 0; k < 4; k++) {
                            float w = acc_read_f(&a_wgt, v, k);
                            uint32_t j = w > 0.0f ? acc_read_u32(&a_jnt, v, k) : 0u;
                            dst->joints[k] = j <= 65535u ? (uint16_t)j : 0u;
                            dst->weights[k] = w > 0.0f ? w : 0.0f;
                            wsum += dst->weights[k];
                        }
                        if (wsum > 1e-6f) {
                            for (int k = 0; k < 4; k++) dst->weights[k] /= wsum;
                        } else {
                            for (int k = 0; k < 4; k++) {
                                dst->joints[k] = 0;
                                dst->weights[k] = 0.0f;
                            }
                            dst->weights[0] = 1.0f;
                        }
                    } else {
                        dst->weights[0] = 1.0f;
                    }
                }

                int32_t idx_id = -1;
                gltf_acc_t a_idx;
                if (j_int(jp, "indices", &idx_id) &&
                    gltf_get_accessor(root, bin_chunk, bin_len, idx_id, &a_idx) && a_idx.comps == 1) {
                    pr->index_count = a_idx.count;
                    pr->indices = (uint32_t *)malloc(pr->index_count * sizeof(uint32_t));
                    if (pr->indices) {
                        bool bad_idx = false;
                        for (uint32_t k = 0; k < pr->index_count; k++) {
                            uint32_t vi = acc_read_u32(&a_idx, k, 0);
                            if (vi >= pr->vert_count) { bad_idx = true; break; }
                            pr->indices[k] = vi;
                        }
                        if (bad_idx) {
                            free(pr->indices);
                            pr->indices = NULL;
                        }
                    }
                } else {
                    pr->index_count = pr->vert_count;
                    pr->indices = (uint32_t *)malloc(pr->index_count * sizeof(uint32_t));
                    if (pr->indices) {
                        for (uint32_t k = 0; k < pr->index_count; k++) pr->indices[k] = k;
                    }
                }
                if (!pr->indices) { free(pr->verts); pr->verts = NULL; continue; }
                if (!has_norm) compute_flat_normals(pr);
                p_out++;
            }
            m->meshes[mi].prim_count = p_out;
        }
    }

    /* 4. Nodes & Hierarchy. */
    const r2_list *j_nodes = j_list(root, "nodes");
    if (j_nodes && j_nodes->len > 0) {
        m->nodes = (r2_node *)calloc(j_nodes->len, sizeof(r2_node));
        if (m->nodes) m->node_count = j_nodes->len;
        for (uint32_t i = 0; i < m->node_count; i++) {
            m->nodes[i].parent = -1;
            m->nodes[i].mesh_idx = -1;
            m->nodes[i].skin_idx = -1;
            m->nodes[i].r[3] = 1.0f;
            m->nodes[i].s[0] = m->nodes[i].s[1] = m->nodes[i].s[2] = 1.0f;
        }
        for (uint32_t i = 0; i < m->node_count; i++) {
            if (j_nodes->items[i].type != R2_MAP) continue;
            const r2_map *jn = (const r2_map *)j_nodes->items[i].obj;
            r2_node *nd = &m->nodes[i];
            const r2_str *nm = j_str(jn, "name");
            if (nm) nd->name = strdup(nm->data);
            (void)j_int(jn, "mesh", &nd->mesh_idx);
            (void)j_int(jn, "skin", &nd->skin_idx);

            const r2_list *jmat = j_list(jn, "matrix");
            if (jmat && jmat->len == 16) {
                nd->has_matrix = true;
                for (int k = 0; k < 16; k++) nd->matrix[k] = val_num(jmat->items[k]);
                r2_mat4_decompose_trs(nd->matrix, nd->t, nd->r, nd->s);
            } else {
                const r2_list *jt = j_list(jn, "translation");
                const r2_list *jr = j_list(jn, "rotation");
                const r2_list *js = j_list(jn, "scale");
                if (jt && jt->len >= 3) {
                    for (int k = 0; k < 3; k++) nd->t[k] = val_num(jt->items[k]);
                }
                if (jr && jr->len >= 4) {
                    for (int k = 0; k < 4; k++) nd->r[k] = val_num(jr->items[k]);
                    quat_norm(nd->r);
                }
                if (js && js->len >= 3) {
                    for (int k = 0; k < 3; k++) nd->s[k] = val_num(js->items[k]);
                }
            }
            const r2_list *kids = j_list(jn, "children");
            if (kids) {
                for (uint32_t k = 0; k < kids->len; k++) {
                    int32_t cid = (int32_t)val_num(kids->items[k]);
                    if (cid >= 0 && (uint32_t)cid < m->node_count && cid != (int32_t)i) {
                        m->nodes[cid].parent = (int32_t)i;
                    }
                }
            }
        }
        build_topo_order(m);
    }

    /* 5. Skins (arbitrary joint count; > R2_MAX_BONES primitives are auto-partitioned below). */
    const r2_list *j_skins = j_list(root, "skins");
    if (j_skins && j_skins->len > 0) {
        m->skins = (r2_skin *)calloc(j_skins->len, sizeof(r2_skin));
        if (m->skins) m->skin_count = j_skins->len;
        for (uint32_t si = 0; si < m->skin_count; si++) {
            if (j_skins->items[si].type != R2_MAP) continue;
            const r2_map *js = (const r2_map *)j_skins->items[si].obj;
            const r2_list *joints = j_list(js, "joints");
            if (!joints || joints->len == 0 || joints->len > 4096u) continue;
            r2_skin *sk = &m->skins[si];
            sk->joints = (int32_t *)malloc(joints->len * sizeof(int32_t));
            sk->inv_bind = (float *)malloc((size_t)joints->len * 16u * sizeof(float));
            if (!sk->joints || !sk->inv_bind) {
                free(sk->joints); free(sk->inv_bind);
                sk->joints = NULL; sk->inv_bind = NULL;
                continue;
            }
            sk->joint_count = joints->len;
            for (uint32_t j = 0; j < sk->joint_count; j++) {
                sk->joints[j] = (int32_t)val_num(joints->items[j]);
                r2_mat4_identity(&sk->inv_bind[(size_t)j * 16u]);
            }
            int32_t ibm_id = -1;
            gltf_acc_t a_ibm;
            if (j_int(js, "inverseBindMatrices", &ibm_id) &&
                gltf_get_accessor(root, bin_chunk, bin_len, ibm_id, &a_ibm) && a_ibm.comps == 16) {
                uint32_t n = a_ibm.count < sk->joint_count ? a_ibm.count : sk->joint_count;
                for (uint32_t j = 0; j < n; j++) {
                    for (int k = 0; k < 16; k++) {
                        sk->inv_bind[(size_t)j * 16u + (size_t)k] = acc_read_f(&a_ibm, j, k);
                    }
                }
            }
        }
    }

    /* 5b. Deduplicate meshes shared across skins, then clamp & partition > R2_MAX_BONES prims. */
    if (m->node_count > 0 && m->mesh_count > 0 && m->skin_count > 0) {
        /* Pass 1: clone any unmodified mesh referenced with more than one skin binding. */
        uint32_t orig_mesh_count = m->mesh_count;
        int32_t *mesh_skin = (int32_t *)malloc(orig_mesh_count * sizeof(int32_t));
        if (mesh_skin) {
            for (uint32_t i = 0; i < orig_mesh_count; i++) mesh_skin[i] = -2;
            for (uint32_t ni = 0; ni < m->node_count; ni++) {
                int32_t mi = m->nodes[ni].mesh_idx;
                if (mi < 0 || (uint32_t)mi >= orig_mesh_count) continue;
                int32_t si = m->nodes[ni].skin_idx;
                if (si < 0 || (uint32_t)si >= m->skin_count || m->skins[si].joint_count == 0) si = -1;
                if (mesh_skin[mi] == -2) {
                    mesh_skin[mi] = si;
                } else if (mesh_skin[mi] != si) {
                    r2_mesh_data *nm = (r2_mesh_data *)realloc(m->meshes, (m->mesh_count + 1u) * sizeof(r2_mesh_data));
                    if (!nm) continue;
                    m->meshes = nm;
                    r2_mesh_data *src_m = &m->meshes[mi];
                    r2_mesh_data *dst_m = &m->meshes[m->mesh_count];
                    memset(dst_m, 0, sizeof(*dst_m));
                    dst_m->prims = (r2_prim *)calloc(src_m->prim_count, sizeof(r2_prim));
                    if (!dst_m->prims) continue;
                    dst_m->prim_count = src_m->prim_count;
                    for (uint32_t pi = 0; pi < src_m->prim_count; pi++) {
                        r2_prim *sp = &src_m->prims[pi], *dp = &dst_m->prims[pi];
                        *dp = *sp;
                        dp->gl_vao = dp->gl_vbo = dp->gl_ibo = 0;
                        dp->bone_map = NULL;
                        dp->bone_map_count = 0;
                        dp->verts = (r2_vertex *)malloc(sp->vert_count * sizeof(r2_vertex));
                        dp->indices = (uint32_t *)malloc(sp->index_count * sizeof(uint32_t));
                        if (dp->verts && dp->indices) {
                            memcpy(dp->verts, sp->verts, sp->vert_count * sizeof(r2_vertex));
                            memcpy(dp->indices, sp->indices, sp->index_count * sizeof(uint32_t));
                        } else {
                            free(dp->verts); free(dp->indices);
                            dp->verts = NULL; dp->indices = NULL;
                            dp->vert_count = dp->index_count = 0;
                        }
                    }
                    m->nodes[ni].mesh_idx = (int32_t)m->mesh_count;
                    m->mesh_count++;
                }
            }
            free(mesh_skin);
        }

        /* Pass 2: clamp joint indices and partition any skinned mesh using joints >= R2_MAX_BONES. */
        bool *mesh_done = (bool *)calloc(m->mesh_count, sizeof(bool));
        for (uint32_t ni = 0; ni < m->node_count; ni++) {
            int32_t mi = m->nodes[ni].mesh_idx;
            int32_t si = m->nodes[ni].skin_idx;
            if (mi < 0 || (uint32_t)mi >= m->mesh_count || si < 0 || (uint32_t)si >= m->skin_count)
                continue;
            const r2_skin *sk = &m->skins[si];
            if (sk->joint_count == 0) continue;
            if (mesh_done && mesh_done[mi]) continue;
            if (mesh_done) mesh_done[mi] = true;

            r2_mesh_data *md = &m->meshes[mi];
            bool need_split = false;
            for (uint32_t pi = 0; pi < md->prim_count; pi++) {
                r2_prim *pr = &md->prims[pi];
                if (!pr->skinned) continue;
                for (uint32_t v = 0; v < pr->vert_count; v++) {
                    for (int k = 0; k < 4; k++) {
                        if (pr->verts[v].joints[k] >= sk->joint_count) pr->verts[v].joints[k] = 0;
                        if (pr->verts[v].joints[k] >= R2_MAX_BONES && pr->verts[v].weights[k] > 0.0f) {
                            need_split = true;
                        }
                    }
                }
            }
            if (!need_split) {
                for (uint32_t pi = 0; pi < md->prim_count; pi++) {
                    r2_prim *pr = &md->prims[pi];
                    if (!pr->skinned) continue;
                    for (uint32_t v = 0; v < pr->vert_count; v++) {
                        for (int k = 0; k < 4; k++) {
                            if (pr->verts[v].joints[k] >= R2_MAX_BONES) pr->verts[v].joints[k] = 0;
                        }
                    }
                }
                continue;
            }

            /* Greedy triangle-batch bone partitioning into <= R2_MAX_BONES sub-primitives. */
            typedef struct {
                uint16_t bone_map[R2_MAX_BONES];
                uint32_t bone_count;
                int32_t *old_to_local;
                uint32_t *tris;
                uint32_t tri_len;
                uint32_t tri_cap;
            } r2_bone_batch;

            r2_prim *new_prims = NULL;
            uint32_t new_count = 0, new_cap = 0;
            bool split_ok = true;

            for (uint32_t pi = 0; pi < md->prim_count && split_ok; pi++) {
                r2_prim *pr = &md->prims[pi];
                if (!pr->skinned || pr->index_count < 3) {
                    if (new_count == new_cap) {
                        uint32_t nc = new_cap ? new_cap * 2u : 4u;
                        r2_prim *tmp = (r2_prim *)realloc(new_prims, nc * sizeof(r2_prim));
                        if (!tmp) { split_ok = false; break; }
                        new_prims = tmp; new_cap = nc;
                    }
                    new_prims[new_count++] = *pr;
                    continue;
                }

                r2_bone_batch *batches = NULL;
                uint32_t bcount = 0, bcap = 0;
                uint32_t ntri = pr->index_count / 3u;
                for (uint32_t t = 0; t < ntri && split_ok; t++) {
                    uint32_t idx3[3] = {pr->indices[t * 3u], pr->indices[t * 3u + 1u], pr->indices[t * 3u + 2u]};
                    uint16_t tjs[12];
                    uint32_t ntj = 0;
                    for (int vi = 0; vi < 3; vi++) {
                        const r2_vertex *vv = &pr->verts[idx3[vi]];
                        for (int k = 0; k < 4; k++) {
                            if (vv->weights[k] <= 0.0f) continue;
                            uint16_t jj = vv->joints[k];
                            bool dup = false;
                            for (uint32_t u = 0; u < ntj; u++) {
                                if (tjs[u] == jj) { dup = true; break; }
                            }
                            if (!dup && ntj < 12u) tjs[ntj++] = jj;
                        }
                    }
                    if (ntj == 0) { tjs[0] = 0; ntj = 1; }

                    int32_t chosen = -1;
                    for (uint32_t bi = 0; bi < bcount; bi++) {
                        uint32_t add = 0;
                        for (uint32_t u = 0; u < ntj; u++) {
                            if (batches[bi].old_to_local[tjs[u]] < 0) add++;
                        }
                        if (batches[bi].bone_count + add <= R2_MAX_BONES) {
                            chosen = (int32_t)bi;
                            break;
                        }
                    }
                    if (chosen < 0) {
                        if (bcount == bcap) {
                            uint32_t nc = bcap ? bcap * 2u : 4u;
                            r2_bone_batch *nb = (r2_bone_batch *)realloc(batches, nc * sizeof(r2_bone_batch));
                            if (!nb) { split_ok = false; break; }
                            batches = nb; bcap = nc;
                        }
                        r2_bone_batch *b = &batches[bcount];
                        memset(b, 0, sizeof(*b));
                        b->old_to_local = (int32_t *)malloc(sk->joint_count * sizeof(int32_t));
                        if (!b->old_to_local) { split_ok = false; break; }
                        for (uint32_t j = 0; j < sk->joint_count; j++) b->old_to_local[j] = -1;
                        chosen = (int32_t)bcount++;
                    }
                    r2_bone_batch *b = &batches[chosen];
                    for (uint32_t u = 0; u < ntj; u++) {
                        uint16_t jj = tjs[u];
                        if (b->old_to_local[jj] < 0) {
                            b->old_to_local[jj] = (int32_t)b->bone_count;
                            b->bone_map[b->bone_count++] = jj;
                        }
                    }
                    if (b->tri_len + 3u > b->tri_cap) {
                        uint32_t nc = b->tri_cap ? b->tri_cap * 2u : 256u;
                        while (nc < b->tri_len + 3u) nc *= 2u;
                        uint32_t *nt = (uint32_t *)realloc(b->tris, nc * sizeof(uint32_t));
                        if (!nt) { split_ok = false; break; }
                        b->tris = nt; b->tri_cap = nc;
                    }
                    b->tris[b->tri_len++] = idx3[0];
                    b->tris[b->tri_len++] = idx3[1];
                    b->tris[b->tri_len++] = idx3[2];
                }

                int32_t *vremap = split_ok ? (int32_t *)malloc(pr->vert_count * sizeof(int32_t)) : NULL;
                if (!vremap) split_ok = false;

                for (uint32_t bi = 0; bi < bcount && split_ok; bi++) {
                    r2_bone_batch *b = &batches[bi];
                    for (uint32_t v = 0; v < pr->vert_count; v++) vremap[v] = -1;
                    uint32_t sub_vc = 0;
                    for (uint32_t k = 0; k < b->tri_len; k++) {
                        uint32_t ov = b->tris[k];
                        if (vremap[ov] < 0) vremap[ov] = (int32_t)sub_vc++;
                    }
                    r2_prim sub = {0};
                    sub.material_idx = pr->material_idx;
                    sub.skinned = true;
                    sub.vert_count = sub_vc;
                    sub.index_count = b->tri_len;
                    sub.bone_map_count = b->bone_count;
                    sub.verts = (r2_vertex *)malloc(sub_vc * sizeof(r2_vertex));
                    sub.indices = (uint32_t *)malloc(b->tri_len * sizeof(uint32_t));
                    sub.bone_map = (uint16_t *)malloc(b->bone_count * sizeof(uint16_t));
                    if (!sub.verts || !sub.indices || !sub.bone_map) {
                        free(sub.verts); free(sub.indices); free(sub.bone_map);
                        split_ok = false;
                        break;
                    }
                    memcpy(sub.bone_map, b->bone_map, b->bone_count * sizeof(uint16_t));
                    sub.bounds_min[0] = sub.bounds_min[1] = sub.bounds_min[2] = 1e30f;
                    sub.bounds_max[0] = sub.bounds_max[1] = sub.bounds_max[2] = -1e30f;
                    for (uint32_t ov = 0; ov < pr->vert_count; ov++) {
                        int32_t nv = vremap[ov];
                        if (nv < 0) continue;
                        r2_vertex vv = pr->verts[ov];
                        for (int k = 0; k < 4; k++) {
                            if (vv.weights[k] > 0.0f && b->old_to_local[vv.joints[k]] >= 0) {
                                vv.joints[k] = (uint16_t)b->old_to_local[vv.joints[k]];
                            } else {
                                vv.joints[k] = 0;
                            }
                        }
                        for (int k = 0; k < 3; k++) {
                            if (vv.pos[k] < sub.bounds_min[k]) sub.bounds_min[k] = vv.pos[k];
                            if (vv.pos[k] > sub.bounds_max[k]) sub.bounds_max[k] = vv.pos[k];
                        }
                        sub.verts[nv] = vv;
                    }
                    for (uint32_t k = 0; k < b->tri_len; k++) {
                        sub.indices[k] = (uint32_t)vremap[b->tris[k]];
                    }
                    if (new_count == new_cap) {
                        uint32_t nc = new_cap ? new_cap * 2u : 4u;
                        r2_prim *tmp = (r2_prim *)realloc(new_prims, nc * sizeof(r2_prim));
                        if (!tmp) {
                            free(sub.verts); free(sub.indices); free(sub.bone_map);
                            split_ok = false;
                            break;
                        }
                        new_prims = tmp; new_cap = nc;
                    }
                    new_prims[new_count++] = sub;
                }

                free(vremap);
                for (uint32_t bi = 0; bi < bcount; bi++) {
                    free(batches[bi].old_to_local);
                    free(batches[bi].tris);
                }
                free(batches);
            }

            if (split_ok) {
                for (uint32_t pi = 0; pi < md->prim_count; pi++) {
                    r2_prim *pr = &md->prims[pi];
                    if (pr->skinned && pr->index_count >= 3) {
                        free(pr->verts);
                        free(pr->indices);
                        free(pr->bone_map);
                    }
                }
                free(md->prims);
                md->prims = new_prims;
                md->prim_count = new_count;
            } else {
                for (uint32_t pi = 0; pi < new_count; pi++) {
                    if (new_prims[pi].bone_map) {
                        free(new_prims[pi].verts);
                        free(new_prims[pi].indices);
                        free(new_prims[pi].bone_map);
                    }
                }
                free(new_prims);
                /* Ensure GPU uniform indices stay < R2_MAX_BONES if partitioning ran out of memory. */
                for (uint32_t pi = 0; pi < md->prim_count; pi++) {
                    r2_prim *pr = &md->prims[pi];
                    if (!pr->skinned) continue;
                    for (uint32_t v = 0; v < pr->vert_count; v++) {
                        for (int k = 0; k < 4; k++) {
                            if (pr->verts[v].joints[k] >= R2_MAX_BONES) pr->verts[v].joints[k] = 0;
                        }
                    }
                }
            }
        }
        free(mesh_done);
    }

    /* 6. Animations. */
    const r2_list *j_anims = j_list(root, "animations");
    if (j_anims && j_anims->len > 0) {
        m->clips = (r2_anim_clip *)calloc(j_anims->len, sizeof(r2_anim_clip));
        if (m->clips) m->clip_count = j_anims->len;
        for (uint32_t ai = 0; ai < m->clip_count; ai++) {
            if (j_anims->items[ai].type != R2_MAP) continue;
            const r2_map *ja = (const r2_map *)j_anims->items[ai].obj;
            r2_anim_clip *cl = &m->clips[ai];
            const r2_str *nm = j_str(ja, "name");
            if (nm && nm->len > 0) {
                cl->name = strdup(nm->data);
            } else {
                char def[32];
                snprintf(def, sizeof(def), "anim_%u", (unsigned)ai);
                cl->name = strdup(def);
            }
            const r2_list *j_chans = j_list(ja, "channels");
            const r2_list *j_samps = j_list(ja, "samplers");
            if (!j_chans || !j_samps || j_chans->len == 0) continue;
            cl->channels = (r2_anim_channel *)calloc(j_chans->len, sizeof(r2_anim_channel));
            if (!cl->channels) continue;

            uint32_t ch_out = 0;
            for (uint32_t ci = 0; ci < j_chans->len; ci++) {
                if (j_chans->items[ci].type != R2_MAP) continue;
                const r2_map *jc = (const r2_map *)j_chans->items[ci].obj;
                const r2_map *tgt = j_map(jc, "target");
                int32_t samp_idx = -1, node_idx = -1;
                if (!tgt || !j_int(jc, "sampler", &samp_idx) || !j_int(tgt, "node", &node_idx))
                    continue;
                if (node_idx < 0 || (uint32_t)node_idx >= m->node_count) continue;
                if (samp_idx < 0 || (uint32_t)samp_idx >= j_samps->len ||
                    j_samps->items[samp_idx].type != R2_MAP) continue;
                const r2_str *path_s = j_str(tgt, "path");
                if (!path_s) continue;
                uint8_t apath;
                int expected_comps;
                if (strcmp(path_s->data, "translation") == 0) { apath = R2_ANIM_T; expected_comps = 3; }
                else if (strcmp(path_s->data, "rotation") == 0) { apath = R2_ANIM_R; expected_comps = 4; }
                else if (strcmp(path_s->data, "scale") == 0) { apath = R2_ANIM_S; expected_comps = 3; }
                else continue;

                const r2_map *jsamp = (const r2_map *)j_samps->items[samp_idx].obj;
                int32_t in_id = -1, out_id = -1;
                gltf_acc_t a_in, a_out;
                if (!j_int(jsamp, "input", &in_id) || !j_int(jsamp, "output", &out_id)) continue;
                if (!gltf_get_accessor(root, bin_chunk, bin_len, in_id, &a_in) || a_in.comps != 1)
                    continue;
                if (!gltf_get_accessor(root, bin_chunk, bin_len, out_id, &a_out) ||
                    a_out.comps != expected_comps) continue;

                uint8_t interp = R2_INTERP_LINEAR;
                const r2_str *is = j_str(jsamp, "interpolation");
                if (is && strcmp(is->data, "STEP") == 0) interp = R2_INTERP_STEP;
                else if (is && strcmp(is->data, "CUBICSPLINE") == 0) interp = R2_INTERP_CUBICSPLINE;

                uint64_t need_out64 = interp == R2_INTERP_CUBICSPLINE ? (uint64_t)a_in.count * 3ull : (uint64_t)a_in.count;
                if (need_out64 > (uint64_t)a_out.count) continue;
                uint32_t need_out = (uint32_t)need_out64;

                r2_anim_channel *dst = &cl->channels[ch_out];
                dst->node_idx = node_idx;
                dst->path = apath;
                dst->interp = interp;
                dst->count = a_in.count;
                dst->times = (float *)malloc(a_in.count * sizeof(float));
                dst->values = (float *)malloc((size_t)need_out * (size_t)expected_comps * sizeof(float));
                if (!dst->times || !dst->values) {
                    free(dst->times); free(dst->values);
                    dst->times = NULL; dst->values = NULL;
                    continue;
                }
                for (uint32_t k = 0; k < a_in.count; k++) {
                    dst->times[k] = acc_read_f(&a_in, k, 0);
                    if (dst->times[k] > cl->duration) cl->duration = dst->times[k];
                }
                for (uint32_t k = 0; k < need_out; k++) {
                    for (int c = 0; c < expected_comps; c++) {
                        dst->values[(size_t)k * (size_t)expected_comps + (size_t)c] = acc_read_f(&a_out, k, c);
                    }
                }
                ch_out++;
            }
            cl->channel_count = ch_out;
        }
    }

    /* 7. Compute bind-pose world AABB (including skinned vertex transforms). */
    m->bounds_min[0] = m->bounds_min[1] = m->bounds_min[2] = 1e30f;
    m->bounds_max[0] = m->bounds_max[1] = m->bounds_max[2] = -1e30f;
    bool have_bounds = false;

    if (m->node_count > 0) {
        r2_pose bind = {0};
        if (r2_pose_alloc(&bind, m->node_count)) {
            r2_model_eval_pose(m, -1, 0.0f, -1, 0.0f, 0.0f, &bind);
            for (uint32_t ni = 0; ni < m->node_count; ni++) {
                int32_t mi = m->nodes[ni].mesh_idx;
                if (mi < 0 || (uint32_t)mi >= m->mesh_count) continue;
                int32_t si = m->nodes[ni].skin_idx;
                const r2_skin *sk = (si >= 0 && (uint32_t)si < m->skin_count && m->skins[si].joint_count > 0)
                                        ? &m->skins[si] : NULL;
                float *j3x4 = NULL;
                if (sk) {
                    j3x4 = (float *)malloc((size_t)sk->joint_count * 12u * sizeof(float));
                    if (j3x4) {
                        float ident[16];
                        r2_mat4_identity(ident);
                        for (uint32_t j = 0; j < sk->joint_count; j++) {
                            int32_t jn = sk->joints[j];
                            if (jn >= 0 && (uint32_t)jn < m->node_count) {
                                float bm[16];
                                r2_mat4_mul(bm, &bind.world_mat[(size_t)jn * 16u], &sk->inv_bind[(size_t)j * 16u]);
                                r2_mat4_to_3x4_rows(&j3x4[(size_t)j * 12u], bm);
                            } else {
                                r2_mat4_to_3x4_rows(&j3x4[(size_t)j * 12u], ident);
                            }
                        }
                    }
                }
                const float *wm = &bind.world_mat[(size_t)ni * 16u];
                for (uint32_t pi = 0; pi < m->meshes[mi].prim_count; pi++) {
                    const r2_prim *pr = &m->meshes[mi].prims[pi];
                    if (pr->vert_count == 0) continue;
                    if (pr->skinned && sk && j3x4) {
                        for (uint32_t v = 0; v < pr->vert_count; v++) {
                            const r2_vertex *vv = &pr->verts[v];
                            float wp[3] = {0.0f, 0.0f, 0.0f};
                            for (int k = 0; k < 4; k++) {
                                float w = vv->weights[k];
                                if (w <= 0.0f) continue;
                                uint32_t lj = vv->joints[k];
                                uint32_t sj = (pr->bone_map && lj < pr->bone_map_count)
                                                  ? (uint32_t)pr->bone_map[lj] : lj;
                                if (sj >= sk->joint_count) sj = 0;
                                const float *bm = &j3x4[(size_t)sj * 12u];
                                wp[0] += w * (bm[0] * vv->pos[0] + bm[1] * vv->pos[1] + bm[2] * vv->pos[2] + bm[3]);
                                wp[1] += w * (bm[4] * vv->pos[0] + bm[5] * vv->pos[1] + bm[6] * vv->pos[2] + bm[7]);
                                wp[2] += w * (bm[8] * vv->pos[0] + bm[9] * vv->pos[1] + bm[10] * vv->pos[2] + bm[11]);
                            }
                            for (int k = 0; k < 3; k++) {
                                if (wp[k] < m->bounds_min[k]) m->bounds_min[k] = wp[k];
                                if (wp[k] > m->bounds_max[k]) m->bounds_max[k] = wp[k];
                            }
                            have_bounds = true;
                        }
                    } else {
                        for (int c = 0; c < 8; c++) {
                            float pt[3] = {
                                (c & 1) ? pr->bounds_max[0] : pr->bounds_min[0],
                                (c & 2) ? pr->bounds_max[1] : pr->bounds_min[1],
                                (c & 4) ? pr->bounds_max[2] : pr->bounds_min[2],
                            };
                            float wp[3];
                            if (sk) memcpy(wp, pt, sizeof(wp));
                            else r2_mat4_transform_point(wp, wm, pt);
                            for (int k = 0; k < 3; k++) {
                                if (wp[k] < m->bounds_min[k]) m->bounds_min[k] = wp[k];
                                if (wp[k] > m->bounds_max[k]) m->bounds_max[k] = wp[k];
                            }
                            have_bounds = true;
                        }
                    }
                }
                free(j3x4);
            }
            r2_pose_free(&bind);
        }
    } else {
        for (uint32_t mi = 0; mi < m->mesh_count; mi++) {
            for (uint32_t pi = 0; pi < m->meshes[mi].prim_count; pi++) {
                const r2_prim *pr = &m->meshes[mi].prims[pi];
                for (int k = 0; k < 3; k++) {
                    if (pr->bounds_min[k] < m->bounds_min[k]) m->bounds_min[k] = pr->bounds_min[k];
                    if (pr->bounds_max[k] > m->bounds_max[k]) m->bounds_max[k] = pr->bounds_max[k];
                }
                have_bounds = true;
            }
        }
    }
    if (!have_bounds) {
        memset(m->bounds_min, 0, sizeof(m->bounds_min));
        memset(m->bounds_max, 0, sizeof(m->bounds_max));
    }

    vm->gc_paused--;
    free(file_buf);
    return m;
}

/* ---- Animation Sampling & Pose Evaluation ---- */

int32_t r2_model_find_clip(const r2_model *m, const char *name) {
    if (!m || !name) return -1;
    for (uint32_t i = 0; i < m->clip_count; i++) {
        if (m->clips[i].name && strcmp(m->clips[i].name, name) == 0) return (int32_t)i;
    }
    return -1;
}

int32_t r2_model_find_node(const r2_model *m, const char *name) {
    if (!m || !name) return -1;
    for (uint32_t i = 0; i < m->node_count; i++) {
        if (m->nodes[i].name && strcmp(m->nodes[i].name, name) == 0) return (int32_t)i;
    }
    return -1;
}

bool r2_pose_alloc(r2_pose *pose, uint32_t node_count) {
    memset(pose, 0, sizeof(*pose));
    if (node_count == 0) return true;
    pose->local_t = (float *)malloc(node_count * 3 * sizeof(float));
    pose->local_r = (float *)malloc(node_count * 4 * sizeof(float));
    pose->local_s = (float *)malloc(node_count * 3 * sizeof(float));
    pose->world_mat = (float *)malloc(node_count * 16 * sizeof(float));
    if (!pose->local_t || !pose->local_r || !pose->local_s || !pose->world_mat) {
        r2_pose_free(pose);
        return false;
    }
    return true;
}

void r2_pose_free(r2_pose *pose) {
    free(pose->local_t);
    free(pose->local_r);
    free(pose->local_s);
    free(pose->world_mat);
    memset(pose, 0, sizeof(*pose));
}

static void sample_channel(const r2_anim_channel *ch, float t, float out[4]) {
    int comps = ch->path == R2_ANIM_R ? 4 : 3;
    uint32_t stride = ch->interp == R2_INTERP_CUBICSPLINE ? (uint32_t)comps * 3u : (uint32_t)comps;
    uint32_t val_off = ch->interp == R2_INTERP_CUBICSPLINE ? (uint32_t)comps : 0u;

    if (ch->count == 0) return;
    if (ch->count == 1 || t <= ch->times[0]) {
        memcpy(out, ch->values + val_off, (size_t)comps * sizeof(float));
        if (comps == 4) quat_norm(out);
        return;
    }
    if (t >= ch->times[ch->count - 1]) {
        memcpy(out, ch->values + (size_t)(ch->count - 1) * stride + val_off,
               (size_t)comps * sizeof(float));
        if (comps == 4) quat_norm(out);
        return;
    }

    /* Binary search for interval [lo, lo + 1]. */
    uint32_t lo = 0, hi = ch->count - 1;
    while (lo + 1 < hi) {
        uint32_t mid = (lo + hi) >> 1;
        if (ch->times[mid] <= t) lo = mid;
        else hi = mid;
    }
    const float *v0 = ch->values + (size_t)lo * stride + val_off;
    const float *v1 = ch->values + (size_t)(lo + 1) * stride + val_off;
    if (ch->interp == R2_INTERP_STEP) {
        memcpy(out, v0, (size_t)comps * sizeof(float));
        if (comps == 4) quat_norm(out);
        return;
    }
    float dt = ch->times[lo + 1] - ch->times[lo];
    float u = dt > 1e-8f ? (t - ch->times[lo]) / dt : 0.0f;

    if (ch->interp == R2_INTERP_CUBICSPLINE) {
        const float *b0 = ch->values + (size_t)lo * stride + (size_t)comps * 2u;
        const float *a1 = ch->values + (size_t)(lo + 1) * stride;
        float u2 = u * u, u3 = u2 * u;
        float h00 = 2.0f * u3 - 3.0f * u2 + 1.0f;
        float h10 = u3 - 2.0f * u2 + u;
        float h01 = -2.0f * u3 + 3.0f * u2;
        float h11 = u3 - u2;
        for (int c = 0; c < comps; c++) {
            out[c] = h00 * v0[c] + h10 * dt * b0[c] + h01 * v1[c] + h11 * dt * a1[c];
        }
        if (comps == 4) quat_norm(out);
        return;
    }

    if (comps == 4) {
        quat_slerp_raw(out, v0, v1, u);
    } else {
        for (int c = 0; c < 3; c++) out[c] = v0[c] + (v1[c] - v0[c]) * u;
    }
}

static float wrap_anim_time(float t, float duration) {
    if (duration <= 1e-8f) return 0.0f;
    if (t >= 0.0f && t <= duration) return t;
    float r = fmodf(t, duration);
    if (r < 0.0f) r += duration;
    return r;
}

static void apply_clip_trs(const r2_model *m, int32_t clip_idx, float time_sec,
                           float *lt, float *lr, float *ls) {
    for (uint32_t i = 0; i < m->node_count; i++) {
        memcpy(&lt[i * 3], m->nodes[i].t, 3 * sizeof(float));
        memcpy(&lr[i * 4], m->nodes[i].r, 4 * sizeof(float));
        memcpy(&ls[i * 3], m->nodes[i].s, 3 * sizeof(float));
    }
    if (clip_idx < 0 || (uint32_t)clip_idx >= m->clip_count) return;
    const r2_anim_clip *cl = &m->clips[clip_idx];
    float t = wrap_anim_time(time_sec, cl->duration);
    for (uint32_t ci = 0; ci < cl->channel_count; ci++) {
        const r2_anim_channel *ch = &cl->channels[ci];
        uint32_t ni = (uint32_t)ch->node_idx;
        if (ni >= m->node_count) continue;
        float tmp[4] = {0, 0, 0, 1};
        sample_channel(ch, t, tmp);
        if (ch->path == R2_ANIM_T) memcpy(&lt[ni * 3], tmp, 3 * sizeof(float));
        else if (ch->path == R2_ANIM_R) memcpy(&lr[ni * 4], tmp, 4 * sizeof(float));
        else if (ch->path == R2_ANIM_S) memcpy(&ls[ni * 3], tmp, 3 * sizeof(float));
    }
}

void r2_model_eval_pose(const r2_model *m, int32_t clip_a, float time_a,
                        int32_t clip_b, float time_b, float blend_w, r2_pose *pose) {
    if (!m || m->node_count == 0) return;
    apply_clip_trs(m, clip_a, time_a, pose->local_t, pose->local_r, pose->local_s);

    if (clip_b >= 0 && blend_w > 0.0f) {
        if (blend_w > 1.0f) blend_w = 1.0f;
        r2_pose pb = {0};
        if (r2_pose_alloc(&pb, m->node_count)) {
            apply_clip_trs(m, clip_b, time_b, pb.local_t, pb.local_r, pb.local_s);
            for (uint32_t i = 0; i < m->node_count; i++) {
                for (int k = 0; k < 3; k++) {
                    pose->local_t[i * 3 + k] += (pb.local_t[i * 3 + k] - pose->local_t[i * 3 + k]) * blend_w;
                    pose->local_s[i * 3 + k] += (pb.local_s[i * 3 + k] - pose->local_s[i * 3 + k]) * blend_w;
                }
                float qout[4];
                quat_slerp_raw(qout, &pose->local_r[i * 4], &pb.local_r[i * 4], blend_w);
                memcpy(&pose->local_r[i * 4], qout, 4 * sizeof(float));
            }
            r2_pose_free(&pb);
        }
    }

    bool has_anim = clip_a >= 0 || (clip_b >= 0 && blend_w > 0.0f);
    for (uint32_t k = 0; k < m->node_count; k++) {
        uint32_t ni = m->topo_order ? m->topo_order[k] : k;
        float local_m[16];
        if (!has_anim && m->nodes[ni].has_matrix) {
            memcpy(local_m, m->nodes[ni].matrix, sizeof(local_m));
        } else {
            r2_mat4_from_trs(local_m, &pose->local_t[ni * 3], &pose->local_r[ni * 4], &pose->local_s[ni * 3]);
        }
        int32_t p = m->nodes[ni].parent;
        if (p >= 0 && (uint32_t)p < m->node_count) {
            r2_mat4_mul(&pose->world_mat[ni * 16], &pose->world_mat[p * 16], local_m);
        } else {
            memcpy(&pose->world_mat[ni * 16], local_m, sizeof(local_m));
        }
    }
}

void r2_model_compute_bones_3x4_mapped(const r2_model *m, const r2_pose *pose, uint32_t skin_idx,
                                       const uint16_t *bone_map, uint32_t bone_map_count,
                                       float out_bones[R2_MAX_BONES * 12]) {
    float ident[16];
    r2_mat4_identity(ident);
    for (uint32_t b = 0; b < R2_MAX_BONES; b++) {
        r2_mat4_to_3x4_rows(&out_bones[b * 12], ident);
    }
    if (!m || !pose || skin_idx >= m->skin_count) return;
    const r2_skin *sk = &m->skins[skin_idx];
    if (!sk->joints || !sk->inv_bind || sk->joint_count == 0) return;
    uint32_t count = (bone_map && bone_map_count > 0) ? bone_map_count : sk->joint_count;
    if (count > R2_MAX_BONES) count = R2_MAX_BONES;
    for (uint32_t b = 0; b < count; b++) {
        uint32_t j = (bone_map && bone_map_count > 0) ? (uint32_t)bone_map[b] : b;
        if (j >= sk->joint_count) continue;
        int32_t node_idx = sk->joints[j];
        if (node_idx < 0 || (uint32_t)node_idx >= m->node_count) continue;
        float bm[16];
        r2_mat4_mul(bm, &pose->world_mat[(size_t)node_idx * 16u], &sk->inv_bind[(size_t)j * 16u]);
        r2_mat4_to_3x4_rows(&out_bones[b * 12], bm);
    }
}

void r2_model_compute_bones_3x4(const r2_model *m, const r2_pose *pose, uint32_t skin_idx,
                                float out_bones[R2_MAX_BONES * 12]) {
    r2_model_compute_bones_3x4_mapped(m, pose, skin_idx, NULL, 0, out_bones);
}
