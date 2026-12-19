#ifndef SOS2_DEFLATE_H
#define SOS2_DEFLATE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A zlib stream (RFC 1950, 1951) that never ends, cut into pieces that each
 * decompress whole: VNC's Tight and ZRLE send a rectangle's bytes this way,
 * the viewer inflating each piece after the ones before it, which its
 * matches may reach back into (kernel/net/remote_desktop.c). Built for
 * speed: LZ77 with one candidate a position and the fixed Huffman codes;
 * a piece those would grow goes as stored blocks. */
enum {
    DEFLATE_WINDOW = 32768,
    DEFLATE_PIECE_MAX = 131072,
    /* What a piece of n bytes compresses to at most is n + DEFLATE_SLACK. */
    DEFLATE_SLACK = 64,
    DEFLATE_HASH_BITS = 15,
    /* The memory a stream needs: its window and the next piece, then a
     * position for each hash. */
    DEFLATE_MEMORY = DEFLATE_WINDOW + DEFLATE_PIECE_MAX + (4 << DEFLATE_HASH_BITS)
};

struct deflate {
    uint8_t *buffer;
    /* The next piece starts at buffer[fill], after the window; offset is
     * buffer[0]'s place in the stream. */
    uint32_t fill, offset;
    bool started; /* the stream's two-byte header has gone out */
};

/* A new stream in memory of DEFLATE_MEMORY bytes, aligned to 4. */
void deflate_init(struct deflate *d, void *memory);
/* Where the next piece's bytes go, most of them at most, which is
 * DEFLATE_PIECE_MAX or fewer. */
uint8_t *deflate_input(struct deflate *d, size_t most);
/* The length bytes written at deflate_input as the stream's next piece, to
 * out, which has room for length + DEFLATE_SLACK. Returns the bytes put. */
size_t deflate_piece(struct deflate *d, size_t length, uint8_t *out);
#endif
