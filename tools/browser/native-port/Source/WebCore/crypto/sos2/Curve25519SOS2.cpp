#include "config.h"
#include "Curve25519SOS2.h"

#ifndef MBEDTLS_CONFIG_FILE
#define MBEDTLS_CONFIG_FILE "sos2/mbedtls_config.h"
#endif
#include <cstring>
#include <mbedtls/platform_util.h>
#include <mbedtls/sha512.h>

namespace WebCore::Curve25519 {

// An element of the field mod 2^255 - 19 as sixteen signed 16-bit limbs.
using Element = int64_t[16];
// A point of edwards25519 in extended coordinates X, Y, Z, T.
using Point = Element[4];

// Limbs, low first, of d, 2d, the square root of -1 and the base point.
static constexpr uint16_t curveD[16] = { 0x78a3, 0x1359, 0x4dca, 0x75eb, 0xd8ab, 0x4141, 0x0a4d, 0x0070, 0xe898, 0x7779, 0x4079, 0x8cc7, 0xfe73, 0x2b6f, 0x6cee, 0x5203 };
static constexpr uint16_t curveD2[16] = { 0xf159, 0x26b2, 0x9b94, 0xebd6, 0xb156, 0x8283, 0x149a, 0x00e0, 0xd130, 0xeef3, 0x80f2, 0x198e, 0xfce7, 0x56df, 0xd9dc, 0x2406 };
static constexpr uint16_t squareRootOfMinusOne[16] = { 0xa0b0, 0x4a0e, 0x1b27, 0xc4ee, 0xe478, 0xad2f, 0x1806, 0x2f43, 0xd7a7, 0x3dfb, 0x0099, 0x2b4d, 0xdf0b, 0x4fc1, 0x2480, 0x2b83 };
static constexpr uint16_t baseX[16] = { 0xd51a, 0x8f25, 0x2d60, 0xc956, 0xa7b2, 0x9525, 0xc760, 0x692c, 0xdc5c, 0xfdd6, 0xe231, 0xc0a4, 0x53fe, 0xcd6e, 0x36d3, 0x2169 };
static constexpr uint16_t baseY[16] = { 0x6658, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666 };
// The order L of the base point, little-endian.
static constexpr uint8_t groupOrder[32] = { 0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde, 0x14, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x10 };

static void load(Element out, const uint16_t* limbs)
{
    for (int i = 0; i < 16; ++i)
        out[i] = limbs[i];
}

static void setInteger(Element out, int64_t value)
{
    out[0] = value;
    for (int i = 1; i < 16; ++i)
        out[i] = 0;
}

static void propagateCarries(Element element)
{
    for (int i = 0; i < 16; ++i) {
        element[i] += 1 << 16;
        int64_t carry = element[i] >> 16;
        element[(i + 1) * (i < 15)] += carry - 1 + 37 * (carry - 1) * (i == 15);
        element[i] -= carry << 16;
    }
}

// Swaps p and q when bit is 1, in constant time.
static void conditionalSwap(Element p, Element q, int64_t bit)
{
    int64_t mask = ~(bit - 1);
    for (int i = 0; i < 16; ++i) {
        int64_t t = mask & (p[i] ^ q[i]);
        p[i] ^= t;
        q[i] ^= t;
    }
}

static void pack(uint8_t* out, const Element element)
{
    Element t, m;
    memcpy(t, element, sizeof(Element));
    propagateCarries(t);
    propagateCarries(t);
    propagateCarries(t);
    for (int j = 0; j < 2; ++j) {
        m[0] = t[0] - 0xffed;
        for (int i = 1; i < 15; ++i) {
            m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1);
            m[i - 1] &= 0xffff;
        }
        m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
        int64_t borrow = (m[15] >> 16) & 1;
        m[14] &= 0xffff;
        conditionalSwap(t, m, 1 - borrow);
    }
    for (int i = 0; i < 16; ++i) {
        out[2 * i] = static_cast<uint8_t>(t[i]);
        out[2 * i + 1] = static_cast<uint8_t>(t[i] >> 8);
    }
}

static void unpack(Element out, const uint8_t* bytes)
{
    for (int i = 0; i < 16; ++i)
        out[i] = bytes[2 * i] + (static_cast<int64_t>(bytes[2 * i + 1]) << 8);
    out[15] &= 0x7fff;
}

static bool equal(const Element a, const Element b)
{
    uint8_t packedA[32];
    uint8_t packedB[32];
    pack(packedA, a);
    pack(packedB, b);
    return !memcmp(packedA, packedB, 32);
}

static int parity(const Element element)
{
    uint8_t packed[32];
    pack(packed, element);
    return packed[0] & 1;
}

static void add(Element out, const Element a, const Element b)
{
    for (int i = 0; i < 16; ++i)
        out[i] = a[i] + b[i];
}

static void subtract(Element out, const Element a, const Element b)
{
    for (int i = 0; i < 16; ++i)
        out[i] = a[i] - b[i];
}

static void multiply(Element out, const Element a, const Element b)
{
    int64_t t[31] = { };
    for (int i = 0; i < 16; ++i) {
        for (int j = 0; j < 16; ++j)
            t[i + j] += a[i] * b[j];
    }
    for (int i = 0; i < 15; ++i)
        t[i] += 38 * t[i + 16];
    for (int i = 0; i < 16; ++i)
        out[i] = t[i];
    propagateCarries(out);
    propagateCarries(out);
}

static void square(Element out, const Element a)
{
    multiply(out, a, a);
}

static void invert(Element out, const Element in)
{
    Element c;
    memcpy(c, in, sizeof(Element));
    for (int a = 253; a >= 0; --a) {
        square(c, c);
        if (a != 2 && a != 4)
            multiply(c, c, in);
    }
    memcpy(out, c, sizeof(Element));
}

// Raises to the power (p - 5) / 8, the core of a square root.
static void power2523(Element out, const Element in)
{
    Element c;
    memcpy(c, in, sizeof(Element));
    for (int a = 250; a >= 0; --a) {
        square(c, c);
        if (a != 1)
            multiply(c, c, in);
    }
    memcpy(out, c, sizeof(Element));
}

void x25519(std::span<uint8_t, 32> result, std::span<const uint8_t, 32> scalar, std::span<const uint8_t, 32> u)
{
    uint8_t clamped[32];
    memcpy(clamped, scalar.data(), 32);
    clamped[31] = (clamped[31] & 127) | 64;
    clamped[0] &= 248;
    Element x, a, b, c, d, e, f, constant;
    unpack(x, u.data());
    memcpy(b, x, sizeof(Element));
    setInteger(a, 1);
    setInteger(c, 0);
    setInteger(d, 1);
    setInteger(constant, 0xdb41);
    constant[1] = 1;
    for (int i = 254; i >= 0; --i) {
        int64_t bit = (clamped[i >> 3] >> (i & 7)) & 1;
        conditionalSwap(a, b, bit);
        conditionalSwap(c, d, bit);
        add(e, a, c);
        subtract(a, a, c);
        add(c, b, d);
        subtract(b, b, d);
        square(d, e);
        square(f, a);
        multiply(a, c, a);
        multiply(c, b, e);
        add(e, a, c);
        subtract(a, a, c);
        square(b, a);
        subtract(c, d, f);
        multiply(a, c, constant);
        add(a, a, d);
        multiply(c, c, a);
        multiply(a, d, f);
        multiply(d, b, x);
        square(b, e);
        conditionalSwap(a, b, bit);
        conditionalSwap(c, d, bit);
    }
    invert(c, c);
    multiply(a, a, c);
    pack(result.data(), a);
    mbedtls_platform_zeroize(clamped, sizeof(clamped));
    mbedtls_platform_zeroize(x, sizeof(x));
    mbedtls_platform_zeroize(a, sizeof(a));
    mbedtls_platform_zeroize(b, sizeof(b));
    mbedtls_platform_zeroize(c, sizeof(c));
    mbedtls_platform_zeroize(d, sizeof(d));
    mbedtls_platform_zeroize(e, sizeof(e));
    mbedtls_platform_zeroize(f, sizeof(f));
}

void x25519PublicKey(std::span<uint8_t, 32> result, std::span<const uint8_t, 32> scalar)
{
    static constexpr uint8_t basePoint[32] = { 9 };
    x25519(result, scalar, basePoint);
}

// p += q, with the complete twisted Edwards addition law.
static void pointAdd(Point p, Point q)
{
    Element a, b, c, d, t, e, f, g, h;
    subtract(a, p[1], p[0]);
    subtract(t, q[1], q[0]);
    multiply(a, a, t);
    add(b, p[0], p[1]);
    add(t, q[0], q[1]);
    multiply(b, b, t);
    multiply(c, p[3], q[3]);
    load(t, curveD2);
    multiply(c, c, t);
    multiply(d, p[2], q[2]);
    add(d, d, d);
    subtract(e, b, a);
    subtract(f, d, c);
    add(g, d, c);
    add(h, b, a);
    multiply(p[0], e, f);
    multiply(p[1], h, g);
    multiply(p[2], g, f);
    multiply(p[3], e, h);
}

static void pointSwap(Point p, Point q, int64_t bit)
{
    for (int i = 0; i < 4; ++i)
        conditionalSwap(p[i], q[i], bit);
}

static void packPoint(uint8_t* out, Point p)
{
    Element inverseZ, x, y;
    invert(inverseZ, p[2]);
    multiply(x, p[0], inverseZ);
    multiply(y, p[1], inverseZ);
    pack(out, y);
    out[31] ^= parity(x) << 7;
}

// p = s * q in constant time; q is left changed.
static void scalarMultiply(Point p, Point q, const uint8_t* s)
{
    setInteger(p[0], 0);
    setInteger(p[1], 1);
    setInteger(p[2], 1);
    setInteger(p[3], 0);
    for (int i = 255; i >= 0; --i) {
        int64_t bit = (s[i / 8] >> (i & 7)) & 1;
        pointSwap(p, q, bit);
        pointAdd(q, p);
        pointAdd(p, p);
        pointSwap(p, q, bit);
    }
}

static void scalarMultiplyBase(Point p, const uint8_t* s)
{
    Point q;
    load(q[0], baseX);
    load(q[1], baseY);
    setInteger(q[2], 1);
    multiply(q[3], q[0], q[1]);
    scalarMultiply(p, q, s);
}

// Reduces the 64-byte little-endian x mod L into out.
static void reduceModL(uint8_t* out, int64_t x[64])
{
    for (int i = 63; i >= 32; --i) {
        int64_t carry = 0;
        int j;
        for (j = i - 32; j < i - 12; ++j) {
            x[j] += carry - 16 * x[i] * groupOrder[j - (i - 32)];
            carry = (x[j] + 128) >> 8;
            x[j] -= carry << 8;
        }
        x[j] += carry;
        x[i] = 0;
    }
    int64_t carry = 0;
    for (int j = 0; j < 32; ++j) {
        x[j] += carry - (x[31] >> 4) * groupOrder[j];
        carry = x[j] >> 8;
        x[j] &= 255;
    }
    for (int j = 0; j < 32; ++j)
        x[j] -= carry * groupOrder[j];
    for (int i = 0; i < 32; ++i) {
        x[i + 1] += x[i] >> 8;
        out[i] = static_cast<uint8_t>(x[i]);
    }
}

// SHA-512 of the parts, reduced mod L into the first 32 bytes of digest.
static void hashModL(uint8_t digest[64], std::span<const uint8_t> first, std::span<const uint8_t> second, std::span<const uint8_t> message)
{
    mbedtls_sha512_context context;
    mbedtls_sha512_init(&context);
    mbedtls_sha512_starts(&context, 0);
    mbedtls_sha512_update(&context, first.data(), first.size());
    mbedtls_sha512_update(&context, second.data(), second.size());
    mbedtls_sha512_update(&context, message.data(), message.size());
    mbedtls_sha512_finish(&context, digest);
    mbedtls_sha512_free(&context);
    int64_t x[64];
    for (int i = 0; i < 64; ++i)
        x[i] = digest[i];
    reduceModL(digest, x);
    mbedtls_platform_zeroize(x, sizeof(x));
}

// The secret scalar (first half) and nonce prefix (second half) of a seed.
static void expandSeed(uint8_t expanded[64], std::span<const uint8_t, 32> seed)
{
    mbedtls_sha512(seed.data(), seed.size(), expanded, 0);
    expanded[0] &= 248;
    expanded[31] &= 127;
    expanded[31] |= 64;
}

void ed25519PublicKey(std::span<uint8_t, 32> result, std::span<const uint8_t, 32> seed)
{
    uint8_t expanded[64];
    expandSeed(expanded, seed);
    Point p;
    scalarMultiplyBase(p, expanded);
    packPoint(result.data(), p);
    mbedtls_platform_zeroize(expanded, sizeof(expanded));
}

void ed25519Sign(std::span<uint8_t, 64> signature, std::span<const uint8_t, 32> seed, std::span<const uint8_t> message)
{
    uint8_t expanded[64];
    expandSeed(expanded, seed);
    uint8_t publicKey[32];
    Point p;
    scalarMultiplyBase(p, expanded);
    packPoint(publicKey, p);

    uint8_t nonce[64];
    hashModL(nonce, std::span { expanded }.subspan(32), { }, message);
    scalarMultiplyBase(p, nonce);
    packPoint(signature.data(), p);

    uint8_t challenge[64];
    hashModL(challenge, signature.first<32>(), publicKey, message);
    int64_t x[64] = { };
    for (int i = 0; i < 32; ++i)
        x[i] = nonce[i];
    for (int i = 0; i < 32; ++i) {
        for (int j = 0; j < 32; ++j)
            x[i + j] += challenge[i] * static_cast<int64_t>(expanded[j]);
    }
    reduceModL(signature.data() + 32, x);
    mbedtls_platform_zeroize(x, sizeof(x));
    mbedtls_platform_zeroize(p, sizeof(p));
    mbedtls_platform_zeroize(expanded, sizeof(expanded));
    mbedtls_platform_zeroize(nonce, sizeof(nonce));
}

// Decodes -P from its encoding, refusing non-canonical ones (RFC 8032 5.1.3).
static bool unpackNegative(Point r, const uint8_t* bytes)
{
    Element t, check, numerator, denominator, denominator2, denominator4, denominator6;
    setInteger(r[2], 1);
    unpack(r[1], bytes);
    uint8_t canonical[32];
    pack(canonical, r[1]);
    if (memcmp(canonical, bytes, 31) || canonical[31] != (bytes[31] & 0x7f))
        return false;
    square(numerator, r[1]);
    load(t, curveD);
    multiply(denominator, numerator, t);
    subtract(numerator, numerator, r[2]);
    add(denominator, r[2], denominator);
    square(denominator2, denominator);
    square(denominator4, denominator2);
    multiply(denominator6, denominator4, denominator2);
    multiply(t, denominator6, numerator);
    multiply(t, t, denominator);
    power2523(t, t);
    multiply(t, t, numerator);
    multiply(t, t, denominator);
    multiply(t, t, denominator);
    multiply(r[0], t, denominator);
    square(check, r[0]);
    multiply(check, check, denominator);
    if (!equal(check, numerator)) {
        load(t, squareRootOfMinusOne);
        multiply(r[0], r[0], t);
    }
    square(check, r[0]);
    multiply(check, check, denominator);
    if (!equal(check, numerator))
        return false;
    int sign = bytes[31] >> 7;
    setInteger(t, 0);
    if (sign && equal(r[0], t))
        return false;
    if (parity(r[0]) == sign)
        subtract(r[0], t, r[0]);
    multiply(r[3], r[0], r[1]);
    return true;
}

// Whether 8 * p is the identity, that is whether p has order 1, 2, 4 or 8.
static bool hasSmallOrder(Point p)
{
    Point q;
    memcpy(q, p, sizeof(Point));
    for (int i = 0; i < 3; ++i)
        pointAdd(q, q);
    Element zero;
    setInteger(zero, 0);
    return equal(q[0], zero);
}

static bool isReducedScalar(const uint8_t* s)
{
    for (int i = 31; i >= 0; --i) {
        if (s[i] != groupOrder[i])
            return s[i] < groupOrder[i];
    }
    return false;
}

bool ed25519Verify(std::span<const uint8_t, 64> signature, std::span<const uint8_t, 32> publicKey, std::span<const uint8_t> message)
{
    // RFC 8032 5.1.7 checked without the cofactor, as the Web Platform Tests
    // expect, refusing like GCrypt public keys and R of small order.
    Point a, r;
    if (!isReducedScalar(signature.data() + 32) || !unpackNegative(a, publicKey.data()) || !unpackNegative(r, signature.data()) || hasSmallOrder(a) || hasSmallOrder(r))
        return false;
    uint8_t challenge[64];
    hashModL(challenge, signature.first<32>(), publicKey, message);
    Point p, q;
    scalarMultiply(p, a, challenge);
    scalarMultiplyBase(q, signature.data() + 32);
    pointAdd(p, q);
    uint8_t check[32];
    packPoint(check, p);
    return !memcmp(check, signature.data(), 32);
}

} // namespace WebCore::Curve25519
