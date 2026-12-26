#include "deflate.h"
#include "platform.h"
#include "wire.h"

/* The encoder (deflate.h). Matches are 3 to 258 bytes at most
 * DEFLATE_WINDOW back, found through one table of each 3-byte hash's latest
 * position in the stream. A stale or colliding position only costs a
 * comparison: a match is used only where the bytes agree. */
enum {
    MATCH_MIN = 3,
    MATCH_MAX = 258,
    STORED_MAX = 65535,
    /* How often a piece's codes are weighed against its bytes: noise goes
     * stored once they take more. */
    STORED_AFTER = 16384,
    BUFFER = DEFLATE_WINDOW + DEFLATE_PIECE_MAX
};

/* Fixed Huffman codes (RFC 1951 3.2.6), bit-reversed to go out least
 * significant bit first; the length symbols' bases and extra bits. */
/* Built and read only on CPU 0. Ordinary BSS is uncached on the phones. */
static uint16_t literal_codes[288] CPU_PRIVATE;
static uint8_t literal_bits[288] CPU_PRIVATE;
static uint8_t distance_codes[30] CPU_PRIVATE;
static uint8_t length_symbols[MATCH_MAX + 1] CPU_PRIVATE;
static const uint16_t length_base[29] = {3,  4,  5,  6,  7,  8,  9,   10,  11,  13,
                                         15, 17, 19, 23, 27, 31, 35,  43,  51,  59,
                                         67, 83, 99, 115, 131, 163, 195, 227, 258};
static const uint8_t length_extra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                         2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};

static unsigned reversed(unsigned code, unsigned bits) {
    unsigned out = 0;
    for (unsigned i = 0; i < bits; ++i) out |= (code >> i & 1) << (bits - 1 - i);
    return out;
}

static void tables(void) {
    if (literal_bits[0]) return;
    for (unsigned s = 0; s < 288; ++s) {
        unsigned code, bits;
        if (s < 144) code = 0x30 + s, bits = 8;
        else if (s < 256) code = 0x190 + s - 144, bits = 9;
        else if (s < 280) code = s - 256, bits = 7;
        else code = 0xc0 + s - 280, bits = 8;
        literal_codes[s] = (uint16_t)reversed(code, bits);
        literal_bits[s] = (uint8_t)bits;
    }
    for (unsigned s = 0; s < 30; ++s) distance_codes[s] = (uint8_t)reversed(s, 5);
    for (unsigned s = 0, length = MATCH_MIN; length <= MATCH_MAX; ++length) {
        while (s < 28 && length >= length_base[s + 1]) ++s;
        length_symbols[length] = (uint8_t)s;
    }
}

struct bits {
    uint8_t *out;
    uint64_t pending;
    unsigned count;
};

/* Up to 32 bits, least significant first. */
static void put(struct bits *b, uint32_t value, unsigned count) {
    b->pending |= (uint64_t)value << b->count;
    b->count += count;
    if (b->count >= 32) {
        put32(b->out, (uint32_t)b->pending);
        b->out += 4;
        b->pending >>= 32;
        b->count -= 32;
    }
}

/* The pending bits and zeros to the byte's end. */
static void align(struct bits *b) {
    for (; b->count > 0; b->count = b->count > 8 ? b->count - 8 : 0) {
        *b->out++ = (uint8_t)b->pending;
        b->pending >>= 8;
    }
    b->pending = 0;
}

static void literal(struct bits *b, unsigned symbol) {
    put(b, literal_codes[symbol], literal_bits[symbol]);
}

static void match(struct bits *b, unsigned length, unsigned distance) {
    unsigned s = length_symbols[length];
    literal(b, 257 + s);
    if (length_extra[s]) put(b, length - length_base[s], length_extra[s]);
    /* Distance codes 2k+2 and 2k+3 cover 2^k values each from 2^k*2+1 on. */
    unsigned x = distance - 1, code = x, extra = 0;
    if (x >= 4) {
        unsigned top = 31 - (unsigned)__builtin_clz(x);
        extra = top - 1;
        code = 2 * top + (x >> extra & 1);
    }
    put(b, distance_codes[code], 5);
    if (extra) put(b, x & ((1u << extra) - 1), extra);
}

/* Each hash's latest position in the stream, after the buffer. */
static uint32_t *heads(const struct deflate *d) { return (uint32_t *)(d->buffer + BUFFER); }

static uint32_t hash(const uint8_t *p) {
    return ((uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16) * 0x9e3779b1u >>
           (32 - DEFLATE_HASH_BITS);
}

void deflate_init(struct deflate *d, void *memory) {
    tables();
    d->buffer = memory;
    /* Every position points far behind the stream's start. */
    memset(heads(d), 0, (size_t)4 << DEFLATE_HASH_BITS);
    d->fill = 0;
    d->offset = 1u << 31;
    d->started = false;
}

uint8_t *deflate_input(struct deflate *d, size_t most) {
    /* Once the piece would not fit, the window moves to the buffer's
     * start: a window and a piece always fit. */
    if (d->fill + most > BUFFER) {
        memmove(d->buffer, d->buffer + d->fill - DEFLATE_WINDOW, DEFLATE_WINDOW);
        d->offset += d->fill - DEFLATE_WINDOW;
        d->fill = DEFLATE_WINDOW;
    }
    return d->buffer + d->fill;
}

static size_t stored(const uint8_t *in, size_t length, uint8_t *out) {
    uint8_t *start = out;
    do {
        unsigned n = length < STORED_MAX ? (unsigned)length : STORED_MAX;
        /* Not final, type 0, then the byte's other five bits; the length
         * and its complement. */
        *out = 0;
        put16(out + 1, (uint16_t)n);
        put16(out + 3, (uint16_t)~n);
        memcpy(out + 5, in, n);
        out += 5 + n;
        in += n;
        length -= n;
    } while (length);
    return (size_t)(out - start);
}

size_t deflate_piece(struct deflate *d, size_t length, uint8_t *out) {
    uint8_t *begin = out, *window = d->buffer;
    uint32_t *head_of = heads(d);
    if (!d->started) { /* deflate, a 32 KB window, fastest; checked by 31 */
        *out++ = 0x78;
        *out++ = 0x01;
        d->started = true;
    }
    uint8_t *body = out;
    /* Past this the codes take more than the bytes: stored blocks then. */
    const uint8_t *limit = body + length + 8;
    struct bits b = {out, 0, 0};
    put(&b, 2, 3); /* not final, fixed codes */
    uint32_t first = d->fill, at = first, end = first + (uint32_t)length;
    uint32_t check = first + STORED_AFTER;
    while (at < end && b.out < limit) {
        if (at >= check) {
            if ((size_t)(b.out - body) > at - first) break;
            check = at + STORED_AFTER;
        }
        unsigned best = 0;
        uint32_t candidate = 0;
        if (end - at >= MATCH_MIN) {
            uint32_t *head = &head_of[hash(window + at)];
            /* Its index in the buffer: wraps high when not in it. */
            candidate = *head - d->offset;
            *head = d->offset + at;
            if (candidate < at && at - candidate <= DEFLATE_WINDOW) {
                unsigned most = end - at < MATCH_MAX ? end - at : MATCH_MAX;
                const uint8_t *p = window + at, *q = window + candidate;
                if (p[0] == q[0] && p[1] == q[1] && p[2] == q[2]) {
                    best = MATCH_MIN;
                    while (best < most && p[best] == q[best]) ++best;
                }
            }
        }
        if (best < MATCH_MIN) {
            literal(&b, window[at++]);
            continue;
        }
        match(&b, best, at - candidate);
        /* A short match's positions start later ones; a long one's are mostly
         * a run, whose own start finds it again. */
        uint32_t next = at + best;
        if (best <= 16)
            for (uint32_t p = at + 1; p < next && end - p >= MATCH_MIN; ++p)
                head_of[hash(window + p)] = d->offset + p;
        at = next;
    }
    if (at < end || b.out >= limit) out = body + stored(window + first, length, body);
    else {
        literal(&b, 256);
        put(&b, 0, 3); /* an empty stored block ends the piece on a byte */
        align(&b);
        out = b.out;
        *out++ = 0;
        *out++ = 0;
        *out++ = 0xff;
        *out++ = 0xff;
    }
    d->fill = end;
    return (size_t)(out - begin);
}
