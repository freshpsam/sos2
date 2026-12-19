#include "config.h"
#include "Curve448SOS2.h"

#include "KeccakSOS2.h"

#ifndef MBEDTLS_CONFIG_FILE
#define MBEDTLS_CONFIG_FILE "sos2/mbedtls_config.h"
#endif
#include <cstring>
#include <mbedtls/platform_util.h>

namespace WebCore::Curve448 {

// An element of the field mod p = 2^448 - 2^224 - 1 as sixteen 28-bit limbs,
// low first, in 32-bit words so that 32-bit processors multiply them natively.
// Between operations a limb may run a few bits over 28: as 2^448 is 2^224 + 1
// mod p, the carry out of the top limb goes into limbs 0 and 8.
using Element = uint32_t[16];
// A point of edwards448 in projective coordinates X, Y, Z: x = X / Z, y = Y / Z.
using Point = Element[3];

static constexpr uint32_t limbMask = 0xfffffff;
// 39081: d is -39081 on edwards448, and (A - 2) / 4 in X448's ladder.
static constexpr Element curveConstant = { 39081 };
// Limbs, low first, of the base point.
static constexpr Element baseX = { 0x70cc05e, 0x26a82bc, 0x0938e26, 0x80e18b0, 0x511433b, 0xf72ab66, 0x412ae1a, 0xa3d3a46, 0xa6de324, 0x0f1767e, 0x4657047, 0x36da9e1, 0x5a622bf, 0xed221d1, 0x66bed0d, 0x4f1970c };
static constexpr Element baseY = { 0x230fa14, 0x08795bf, 0x7c8ad98, 0x132c4ed, 0x9c4fdbd, 0x1ce67c3, 0x73ad3ff, 0x05a0c2d, 0x7789c1e, 0xa398408, 0xa73736c, 0xc7624be, 0x03756c9, 0x2488762, 0x16eb6bc, 0x693f467 };
// The order L of the base point, 2^446 - 13818066809895115352007386748515426880336692474882178609894547503885,
// as 32-bit words, low first.
static constexpr uint32_t groupOrder[14] = { 0xab5844f3, 0x2378c292, 0x8dc58f55, 0x216cc272, 0xaed63690, 0xc44edb49, 0x7cca23e9, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0x3fffffff };

template<typename... Secrets>
static void zeroize(Secrets&... secrets)
{
    (mbedtls_platform_zeroize(&secrets, sizeof(secrets)), ...);
}

static void setInteger(Element out, uint32_t value)
{
    out[0] = value;
    for (int i = 1; i < 16; ++i)
        out[i] = 0;
}

static void propagateCarries(Element element)
{
    for (int i = 0; i < 15; ++i) {
        element[i + 1] += element[i] >> 28;
        element[i] &= limbMask;
    }
    uint32_t carry = element[15] >> 28;
    element[15] &= limbMask;
    element[0] += carry;
    element[8] += carry;
}

// Swaps p and q when bit is 1, in constant time.
static void conditionalSwap(Element p, Element q, uint32_t bit)
{
    uint32_t mask = 0 - bit;
    for (int i = 0; i < 16; ++i) {
        uint32_t t = mask & (p[i] ^ q[i]);
        p[i] ^= t;
        q[i] ^= t;
    }
}

static void pack(uint8_t* out, const Element element)
{
    Element t;
    memcpy(t, element, sizeof(Element));
    propagateCarries(t);
    // Now below 2p: subtracts p, then adds it back if that went below zero.
    int64_t borrow = 0;
    for (int i = 0; i < 16; ++i) {
        borrow += static_cast<int64_t>(t[i]) - (i == 8 ? 0xffffffe : 0xfffffff);
        t[i] = static_cast<uint32_t>(borrow) & limbMask;
        borrow >>= 28;
    }
    uint32_t addBack = static_cast<uint32_t>(borrow);
    uint32_t carry = 0;
    for (int i = 0; i < 16; ++i) {
        carry += t[i] + (addBack & (i == 8 ? 0xffffffe : 0xfffffff));
        t[i] = carry & limbMask;
        carry >>= 28;
    }
    for (int i = 0; i < 8; ++i) {
        uint64_t pair = t[2 * i] | static_cast<uint64_t>(t[2 * i + 1]) << 28;
        for (int j = 0; j < 7; ++j)
            out[7 * i + j] = static_cast<uint8_t>(pair >> (8 * j));
    }
}

// Reads 56 little-endian bytes, which may encode p or more.
static void unpack(Element out, const uint8_t* bytes)
{
    for (int i = 0; i < 8; ++i) {
        uint64_t pair = 0;
        for (int j = 6; j >= 0; --j)
            pair = pair << 8 | bytes[7 * i + j];
        out[2 * i] = static_cast<uint32_t>(pair) & limbMask;
        out[2 * i + 1] = static_cast<uint32_t>(pair >> 28);
    }
}

static bool equal(const Element a, const Element b)
{
    uint8_t packedA[56];
    uint8_t packedB[56];
    pack(packedA, a);
    pack(packedB, b);
    return !memcmp(packedA, packedB, 56);
}

static int parity(const Element element)
{
    uint8_t packed[56];
    pack(packed, element);
    return packed[0] & 1;
}

static void add(Element out, const Element a, const Element b)
{
    for (int i = 0; i < 16; ++i)
        out[i] = a[i] + b[i];
    propagateCarries(out);
}

// Adds 2p to keep the limbs positive.
static void subtract(Element out, const Element a, const Element b)
{
    for (int i = 0; i < 16; ++i)
        out[i] = a[i] + (i == 8 ? 0x1ffffffc : 0x1ffffffe) - b[i];
    propagateCarries(out);
}

static void multiply(Element out, const Element a, const Element b)
{
    uint64_t t[31] = { };
    for (int i = 0; i < 16; ++i) {
        for (int j = 0; j < 16; ++j)
            t[i + j] += static_cast<uint64_t>(a[i]) * b[j];
    }
    // Limb k from 16 up is worth 2^(28 (k - 16)) (2^224 + 1): folds it into
    // limbs k - 8 and k - 16, from the top down.
    for (int k = 30; k >= 16; --k) {
        t[k - 8] += t[k];
        t[k - 16] += t[k];
    }
    for (int i = 0; i < 15; ++i) {
        t[i + 1] += t[i] >> 28;
        t[i] &= limbMask;
    }
    uint64_t carry = t[15] >> 28;
    t[15] &= limbMask;
    t[0] += carry;
    t[8] += carry;
    t[1] += t[0] >> 28;
    t[0] &= limbMask;
    t[9] += t[8] >> 28;
    t[8] &= limbMask;
    for (int i = 0; i < 16; ++i)
        out[i] = static_cast<uint32_t>(t[i]);
}

static void square(Element out, const Element a)
{
    multiply(out, a, a);
}

// Raises to the power (p - 3) / 4 = 2^446 - 2^222 - 1, whose bits below 446
// are all set but bit 222: the core of a square root.
static void raiseToPMinus3Over4(Element out, const Element in)
{
    Element c;
    memcpy(c, in, sizeof(Element));
    for (int a = 444; a >= 0; --a) {
        square(c, c);
        if (a != 222)
            multiply(c, c, in);
    }
    memcpy(out, c, sizeof(Element));
}

// Raises to the power p - 2 = 4 (p - 3) / 4 + 1: the inverse, or 0 for 0.
static void invert(Element out, const Element in)
{
    Element t;
    raiseToPMinus3Over4(t, in);
    square(t, t);
    square(t, t);
    multiply(out, t, in);
}

void x448(std::span<uint8_t, 56> result, std::span<const uint8_t, 56> scalar, std::span<const uint8_t, 56> u)
{
    uint8_t clamped[56];
    memcpy(clamped, scalar.data(), 56);
    clamped[0] &= 252;
    clamped[55] |= 128;
    // The Montgomery ladder of RFC 7748 5, swapping (x2 : z2) and (x3 : z3) in
    // constant time.
    Element x1, x2, z2, x3, z3, a, b, c, d, e;
    unpack(x1, u.data());
    setInteger(x2, 1);
    setInteger(z2, 0);
    memcpy(x3, x1, sizeof(Element));
    setInteger(z3, 1);
    uint32_t swap = 0;
    for (int i = 447; i >= 0; --i) {
        uint32_t bit = (clamped[i >> 3] >> (i & 7)) & 1;
        swap ^= bit;
        conditionalSwap(x2, x3, swap);
        conditionalSwap(z2, z3, swap);
        swap = bit;
        add(a, x2, z2);
        subtract(b, x2, z2);
        add(c, x3, z3);
        subtract(d, x3, z3);
        multiply(d, d, a); // DA
        multiply(c, c, b); // CB
        square(a, a); // AA
        square(b, b); // BB
        add(x3, d, c);
        square(x3, x3);
        subtract(z3, d, c);
        square(z3, z3);
        multiply(z3, z3, x1);
        multiply(x2, a, b);
        subtract(e, a, b); // E
        multiply(z2, e, curveConstant);
        add(z2, z2, a);
        multiply(z2, z2, e);
    }
    conditionalSwap(x2, x3, swap);
    conditionalSwap(z2, z3, swap);
    invert(z2, z2);
    multiply(x2, x2, z2);
    pack(result.data(), x2);
    zeroize(clamped, x2, z2, x3, z3, a, b, c, d, e);
}

void x448PublicKey(std::span<uint8_t, 56> result, std::span<const uint8_t, 56> scalar)
{
    static constexpr uint8_t basePoint[56] = { 5 };
    x448(result, scalar, basePoint);
}

// p += q, with the complete addition law of edwards448 (RFC 8032 5.2.4), which
// also doubles.
static void pointAdd(Point p, const Point q)
{
    Element a, b, c, d, e, f, g, h;
    multiply(a, p[2], q[2]); // A = Z1 Z2
    square(b, a); // B = A^2
    multiply(c, p[0], q[0]); // C = X1 X2
    multiply(d, p[1], q[1]); // D = Y1 Y2
    add(e, p[0], p[1]);
    add(h, q[0], q[1]);
    multiply(h, h, e); // H = (X1 + Y1) (X2 + Y2)
    multiply(e, c, d);
    multiply(e, e, curveConstant); // -E = -d C D
    add(f, b, e); // F = B - E
    subtract(g, b, e); // G = B + E
    subtract(h, h, c);
    subtract(h, h, d);
    subtract(d, d, c);
    multiply(p[2], f, g); // Z3 = F G
    multiply(f, f, a);
    multiply(p[0], f, h); // X3 = A F (H - C - D)
    multiply(g, g, a);
    multiply(p[1], g, d); // Y3 = A G (D - C)
}

static void pointSwap(Point p, Point q, uint32_t bit)
{
    for (int i = 0; i < 3; ++i)
        conditionalSwap(p[i], q[i], bit);
}

static void packPoint(uint8_t* out, const Point p)
{
    Element inverseZ, x, y;
    invert(inverseZ, p[2]);
    multiply(x, p[0], inverseZ);
    multiply(y, p[1], inverseZ);
    pack(out, y);
    out[56] = static_cast<uint8_t>(parity(x) << 7);
}

// Decodes a point, refusing non-canonical encodings (RFC 8032 5.2.3).
static bool unpackPoint(Point p, const uint8_t* bytes)
{
    if (bytes[56] & 0x7f)
        return false;
    unpack(p[1], bytes);
    uint8_t canonical[56];
    pack(canonical, p[1]);
    if (memcmp(canonical, bytes, 56))
        return false;
    setInteger(p[2], 1);
    // x^2 = u / v, with u = 1 - y^2 and v = 1 - d y^2; the root
    // (u / v)^((p + 1) / 4) is u^3 v (u^5 v^3)^((p - 3) / 4).
    Element one, u, v, t, root;
    setInteger(one, 1);
    square(t, p[1]);
    multiply(v, t, curveConstant);
    add(v, v, one);
    subtract(u, one, t);
    multiply(t, u, v);
    square(root, u);
    multiply(root, root, t);
    square(t, t);
    multiply(t, t, root);
    raiseToPMinus3Over4(t, t);
    multiply(p[0], root, t);
    square(t, p[0]);
    multiply(t, t, v);
    if (!equal(t, u))
        return false;
    int sign = bytes[56] >> 7;
    setInteger(t, 0);
    if (sign && equal(p[0], t))
        return false;
    if (parity(p[0]) != sign)
        subtract(p[0], t, p[0]);
    return true;
}

// Whether p has order 1, 2 or 4: then, and only then, 4 * p has x = 0, as no
// point has order 8.
static bool hasSmallOrder(const Point p)
{
    Point q;
    memcpy(q, p, sizeof(Point));
    pointAdd(q, q);
    pointAdd(q, q);
    Element zero;
    setInteger(zero, 0);
    return equal(q[0], zero);
}

// p = s * q for a little-endian s below 2^448, in constant time; q is left changed.
static void scalarMultiply(Point p, Point q, const uint8_t* s)
{
    setInteger(p[0], 0);
    setInteger(p[1], 1);
    setInteger(p[2], 1);
    for (int i = 447; i >= 0; --i) {
        uint32_t bit = (s[i >> 3] >> (i & 7)) & 1;
        pointSwap(p, q, bit);
        pointAdd(q, p);
        pointAdd(p, p);
        pointSwap(p, q, bit);
    }
}

static void scalarMultiplyBase(Point p, const uint8_t* s)
{
    Point q;
    memcpy(q[0], baseX, sizeof(Element));
    memcpy(q[1], baseY, sizeof(Element));
    setInteger(q[2], 1);
    scalarMultiply(p, q, s);
}

// Reduces the little-endian number in bytes mod L into out's 57 bytes, in
// constant time: a bit at a time, from the top, doubling and subtracting L
// unless that goes below zero.
static void reduceModL(uint8_t* out, std::span<const uint8_t> bytes)
{
    uint32_t r[14] = { };
    uint32_t difference[14];
    for (size_t i = bytes.size() * 8; i--;) {
        uint32_t bit = (bytes[i / 8] >> (i % 8)) & 1;
        int64_t borrow = 0;
        for (int j = 0; j < 14; ++j) {
            uint32_t doubled = r[j] << 1 | bit;
            bit = r[j] >> 31;
            r[j] = doubled;
            borrow += static_cast<int64_t>(doubled) - groupOrder[j];
            difference[j] = static_cast<uint32_t>(borrow);
            borrow >>= 32;
        }
        uint32_t keep = static_cast<uint32_t>(borrow);
        for (int j = 0; j < 14; ++j)
            r[j] = (r[j] & keep) | (difference[j] & ~keep);
    }
    for (int i = 0; i < 56; ++i)
        out[i] = static_cast<uint8_t>(r[i / 4] >> (8 * (i % 4)));
    out[56] = 0;
    zeroize(r, difference);
}

// out = (a b + c) mod L for 57-byte little-endian a, b and c.
static void multiplyAddModL(uint8_t* out, const uint8_t* a, const uint8_t* b, const uint8_t* c)
{
    uint32_t sums[114] = { };
    for (int i = 0; i < 57; ++i) {
        sums[i] += c[i];
        for (int j = 0; j < 57; ++j)
            sums[i + j] += a[i] * b[j];
    }
    uint8_t bytes[114];
    for (int i = 0; i < 113; ++i) {
        sums[i + 1] += sums[i] >> 8;
        bytes[i] = static_cast<uint8_t>(sums[i]);
    }
    bytes[113] = static_cast<uint8_t>(sums[113]);
    reduceModL(out, bytes);
    zeroize(sums, bytes);
}

// SHAKE256 of dom4(0, context) and the parts, 114 bytes reduced mod L into
// out's 57 (RFC 8032 5.2.6).
static void hashModL(uint8_t* out, std::span<const uint8_t> context, std::span<const uint8_t> first, std::span<const uint8_t> second, std::span<const uint8_t> message)
{
    static constexpr uint8_t prefix[] = { 'S', 'i', 'g', 'E', 'd', '4', '4', '8', 0 };
    uint8_t contextSize = static_cast<uint8_t>(context.size());
    Keccak::Sponge sponge(136);
    sponge.absorb(prefix);
    sponge.absorb({ &contextSize, 1 });
    sponge.absorb(context);
    sponge.absorb(first);
    sponge.absorb(second);
    sponge.absorb(message);
    sponge.finish(0x1f);
    uint8_t digest[114];
    sponge.squeeze(digest);
    reduceModL(out, digest);
    zeroize(digest);
}

// The secret scalar (first 57 bytes) and nonce prefix (last 57) of a seed.
static void expandSeed(uint8_t* expanded, std::span<const uint8_t, 57> seed)
{
    Keccak::shake(256, { expanded, 114 }, seed);
    expanded[0] &= 252;
    expanded[55] |= 128;
    expanded[56] = 0;
}

void ed448PublicKey(std::span<uint8_t, 57> result, std::span<const uint8_t, 57> seed)
{
    uint8_t expanded[114];
    expandSeed(expanded, seed);
    Point p;
    scalarMultiplyBase(p, expanded);
    packPoint(result.data(), p);
    zeroize(expanded);
}

void ed448Sign(std::span<uint8_t, 114> signature, std::span<const uint8_t, 57> seed, std::span<const uint8_t> message, std::span<const uint8_t> context)
{
    uint8_t expanded[114];
    expandSeed(expanded, seed);
    uint8_t publicKey[57];
    Point p;
    scalarMultiplyBase(p, expanded);
    packPoint(publicKey, p);

    uint8_t nonce[57];
    hashModL(nonce, context, std::span { expanded }.subspan(57), { }, message);
    scalarMultiplyBase(p, nonce);
    packPoint(signature.data(), p);

    uint8_t challenge[57];
    hashModL(challenge, context, signature.first<57>(), publicKey, message);
    multiplyAddModL(signature.data() + 57, challenge, expanded, nonce);
    zeroize(expanded, nonce);
}

bool ed448Verify(std::span<const uint8_t, 114> signature, std::span<const uint8_t, 57> publicKey, std::span<const uint8_t> message, std::span<const uint8_t> context)
{
    // RFC 8032 5.2.7 checked without the cofactor, refusing non-canonical
    // encodings, S of L or more, and A and R of small order, as the Web
    // Platform Tests expect of Ed25519.
    uint8_t reducedS[57];
    reduceModL(reducedS, signature.last<57>());
    Point a, r;
    if (context.size() > 255 || memcmp(reducedS, signature.data() + 57, 57) || !unpackPoint(a, publicKey.data()) || !unpackPoint(r, signature.data()) || hasSmallOrder(a) || hasSmallOrder(r))
        return false;
    uint8_t challenge[57];
    hashModL(challenge, context, signature.first<57>(), publicKey, message);
    // [S]B - [k]A should be R.
    Element zero;
    setInteger(zero, 0);
    subtract(a[0], zero, a[0]);
    Point p, q;
    scalarMultiply(p, a, challenge);
    scalarMultiplyBase(q, signature.data() + 57);
    pointAdd(p, q);
    uint8_t check[57];
    packPoint(check, p);
    return !memcmp(check, signature.data(), 57);
}

} // namespace WebCore::Curve448
