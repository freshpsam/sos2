#ifndef SOS2_JPEG_H
#define SOS2_JPEG_H
#include <stddef.h>
#include <stdint.h>

/* Baseline JPEG (ITU T.81) of 0xXXrrggbb pixels for VNC's Tight encoding
 * (vnc_encode.c): YCbCr with chroma halved both ways, the
 * standard's example tables, quantization scaled to a quality from 1 to 100
 * as libjpeg scales it, integer arithmetic only. */
struct jpeg_quality {
    uint8_t tables[2][64];       /* luma, chroma, in zigzag order */
    uint16_t reciprocals[2][64]; /* 2^16 / (8 * step), also in zigzag order */
};

void jpeg_quality_set(struct jpeg_quality *q, unsigned quality);
/* width by height pixels, rows stride pixels apart, as a JPEG file in out,
 * room bytes at most. A large image can span network polls: start at zero,
 * then keep the same input and output until row reaches height. Each call
 * encodes up to bands rows of 16x16 blocks and returns the total bytes so
 * far, or zero if the image does not fit. */
struct jpeg_progress {
    size_t length;
    unsigned row, count;
    uint32_t bits;
    int32_t previous[3];
};
size_t jpeg_encode_bands(struct jpeg_progress *progress, unsigned bands,
                         const struct jpeg_quality *q, const uint32_t *pixels, size_t stride,
                         unsigned width, unsigned height, uint8_t *out, size_t room);
/* End a shorter image at a successful band boundary (0 < row < height).
 * Use the saved progress from before a failed call to keep its prefix. */
size_t jpeg_finish_bands(const struct jpeg_progress *, const struct jpeg_quality *,
                         unsigned width, uint8_t *out);
#endif
