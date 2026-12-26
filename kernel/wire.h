#ifndef SOS2_WIRE_H
#define SOS2_WIRE_H
#include <stdint.h>

/* Little-endian loads and stores at any byte, for wire and file formats. */
static inline uint16_t le16(const void *v) {
    const unsigned char *p = v;
    return (uint16_t)p[0] | (uint16_t)p[1] << 8;
}

static inline uint32_t le32(const void *v) {
    const unsigned char *p = v;
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static inline uint64_t le64(const void *v) {
    const unsigned char *p = v;
    return le32(p) | (uint64_t)le32(p + 4) << 32;
}

static inline void put16(void *v, uint16_t n) {
    unsigned char *p = v;
    p[0] = (unsigned char)n;
    p[1] = (unsigned char)(n >> 8);
}

static inline void put32(void *v, uint32_t n) {
    unsigned char *p = v;
    for (unsigned i = 0; i < 4; ++i) p[i] = (unsigned char)(n >> (8 * i));
}

/* Big-endian ones; the stores return what follows them. */
static inline uint16_t be16(const void *v) {
    const unsigned char *p = v;
    return (uint16_t)(p[0] << 8 | p[1]);
}

static inline uint32_t be32(const void *v) {
    const unsigned char *p = v;
    return (uint32_t)be16(p) << 16 | be16(p + 2);
}

static inline uint64_t be64(const void *v) {
    const unsigned char *p = v;
    return (uint64_t)be32(p) << 32 | be32(p + 4);
}

static inline uint8_t *put_be16(uint8_t *p, unsigned n) {
    p[0] = (uint8_t)(n >> 8);
    p[1] = (uint8_t)n;
    return p + 2;
}

static inline uint8_t *put_be32(uint8_t *p, uint32_t n) {
    return put_be16(put_be16(p, n >> 16), n & 0xffff);
}
#endif
