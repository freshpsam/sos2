#ifndef SOS2_JPEG_H
#define SOS2_JPEG_H
#include <stddef.h>
#include <stdint.h>

/* Baseline JPEG (ITU T.81) of 0xXXrrggbb pixels for VNC's Tight encoding
 * (kernel/net/remote_desktop.c): YCbCr with chroma halved both ways, the
 * standard's example tables, quantization scaled to a quality from 1 to 100
 * as libjpeg scales it, integer arithmetic only. */
struct jpeg_quality {
    uint8_t tables[2][64];       /* luma, chroma, in zigzag order */
    uint16_t reciprocals[2][64]; /* 2^16 / (8 * step), natural order */
};

void jpeg_quality_set(struct jpeg_quality *q, unsigned quality);
/* width by height pixels, rows stride pixels apart, as a complete JPEG
 * file in out. Returns its bytes, or 0 when it needs more than room. */
size_t jpeg_encode(const struct jpeg_quality *q, const uint32_t *pixels, size_t stride,
                   unsigned width, unsigned height, uint8_t *out, size_t room);
#endif
