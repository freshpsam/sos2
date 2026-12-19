#include "config.h"
#include "MLDSASOS2.h"

#include "KeccakSOS2.h"

#ifndef MBEDTLS_CONFIG_FILE
#define MBEDTLS_CONFIG_FILE "sos2/mbedtls_config.h"
#endif
#include <array>
#include <cstring>
#include <mbedtls/platform_util.h>

namespace WebCore::MLDSA {

static constexpr int32_t q = 8380417;
static constexpr unsigned maximumK = 8;
static constexpr unsigned maximumL = 7;

// A polynomial of R_q or of its NTT domain T_q.
using Polynomial = int32_t[256];
// A polynomial with small coefficients: s1 and s2 (at most eta), t0 (at most
// 2^12) or t1 (10 bits).
using SmallPolynomial = int16_t[256];

// FIPS 204's parameter sets (table 1). gamma1 is 2^gamma1Bits; challengeSize
// is lambda / 4, the size of c-tilde.
struct Rank {
    unsigned k;
    unsigned l;
    unsigned eta;
    unsigned tau;
    unsigned challengeSize;
    unsigned gamma1Bits;
    int32_t gamma2;
    int32_t beta;
    unsigned omega;
};

static Rank rank(Parameters parameters)
{
    switch (parameters) {
    case Parameters::MLDSA44:
        return { 4, 4, 2, 39, 32, 17, (q - 1) / 88, 78, 80 };
    case Parameters::MLDSA65:
        return { 6, 5, 4, 49, 48, 19, (q - 1) / 32, 196, 55 };
    case Parameters::MLDSA87:
        break;
    }
    return { 8, 7, 2, 60, 64, 19, (q - 1) / 32, 120, 75 };
}

// Products reduce in Montgomery form, with R = 2^32: qInverse is q^-1 mod R.
static constexpr int32_t qInverse = 58728449;
static_assert(static_cast<uint32_t>(q) * static_cast<uint32_t>(qInverse) == 1);

static constexpr uint64_t power(uint64_t base, unsigned exponent)
{
    uint64_t result = 1;
    for (; exponent; exponent >>= 1, base = base * base % q) {
        if (exponent & 1)
            result = result * base % q;
    }
    return result;
}

// zeta^BitRev8(i) R mod q, centered, for zeta = 1753, the 512th root of unity
// mod q (appendix B).
static constexpr auto zetas = [] {
    std::array<int32_t, 256> table { };
    for (unsigned i = 0; i < 256; ++i) {
        unsigned exponent = 0;
        for (unsigned bit = 0; bit < 8; ++bit)
            exponent |= ((i >> bit) & 1) << (7 - bit);
        int32_t value = static_cast<int32_t>((power(1753, exponent) << 32) % q);
        table[i] = value > q / 2 ? value - q : value;
    }
    return table;
}();

template<typename... Secrets>
static void zeroize(Secrets&... secrets)
{
    (mbedtls_platform_zeroize(&secrets, sizeof(secrets)), ...);
}

// a R^-1 mod q, in (-q, q), for |a| < 2^31 q.
static int32_t montgomeryReduce(int64_t a)
{
    int32_t t = static_cast<int32_t>(static_cast<uint32_t>(a) * static_cast<uint32_t>(qInverse));
    return static_cast<int32_t>((a - static_cast<int64_t>(t) * q) >> 32);
}

// a mod q, from -6283009 to 6283008, for a up to 2^31 - 2^22 - 1.
static int32_t reduce(int32_t a)
{
    return a - ((a + (1 << 22)) >> 23) * q;
}

// a mod q, from 0 to q - 1.
static int32_t freeze(int32_t a)
{
    a = reduce(a);
    return a + ((a >> 31) & q);
}

// NTT and NTT^-1 (algorithms 41 and 42). NTT^-1 takes a sum of products from
// multiplyAdd() and removes their R^-1 as it scales: its result is in (-q, q).
static void ntt(Polynomial a)
{
    unsigned m = 0;
    for (unsigned length = 128; length; length /= 2) {
        for (unsigned start = 0; start < 256; start += 2 * length) {
            int64_t zeta = zetas[++m];
            for (unsigned j = start; j < start + length; ++j) {
                int32_t t = montgomeryReduce(zeta * a[j + length]);
                a[j + length] = a[j] - t;
                a[j] = a[j] + t;
            }
        }
    }
}

static void inverseNTT(Polynomial a)
{
    // R^2 / 256 mod q.
    static constexpr int64_t scale = power(2, 56);
    // Sums double at each level: below 2^23 here, they stay below 2^31.
    for (unsigned j = 0; j < 256; ++j)
        a[j] = reduce(a[j]);
    unsigned m = 256;
    for (unsigned length = 1; length < 256; length *= 2) {
        for (unsigned start = 0; start < 256; start += 2 * length) {
            int64_t zeta = -zetas[--m];
            for (unsigned j = start; j < start + length; ++j) {
                int32_t t = a[j];
                a[j] = t + a[j + length];
                a[j + length] = montgomeryReduce(zeta * (t - a[j + length]));
            }
        }
    }
    for (unsigned j = 0; j < 256; ++j)
        a[j] = montgomeryReduce(scale * a[j]);
}

// sum += a b R^-1, entry by entry in T_q.
static void multiplyAdd(Polynomial sum, const Polynomial a, const Polynomial b)
{
    for (unsigned j = 0; j < 256; ++j)
        sum[j] += montgomeryReduce(static_cast<int64_t>(a[j]) * b[j]);
}

// RejNTTPoly (algorithm 30): A-hat[row, column] (ExpandA, algorithm 32), from
// SHAKE128 of rho || column || row.
static void sampleUniform(Polynomial a, std::span<const uint8_t, 32> rho, unsigned column, unsigned row)
{
    Keccak::Sponge xof(168);
    const uint8_t indices[2] = { static_cast<uint8_t>(column), static_cast<uint8_t>(row) };
    xof.absorb(rho);
    xof.absorb(indices);
    xof.finish(0x1f);
    for (unsigned j = 0; j < 256;) {
        uint8_t b[3];
        xof.squeeze(b);
        int32_t value = b[0] | b[1] << 8 | (b[2] & 0x7f) << 16;
        if (value < q)
            a[j++] = value;
    }
}

// RejBoundedPoly (algorithm 31): s1[index] or s2[index - l] (ExpandS,
// algorithm 33), from SHAKE256 of rho' || IntegerToBytes(index, 2).
static void sampleBounded(Polynomial a, std::span<const uint8_t, 64> seed, unsigned index, unsigned eta)
{
    Keccak::Sponge h(136);
    const uint8_t indexBytes[2] = { static_cast<uint8_t>(index), static_cast<uint8_t>(index >> 8) };
    h.absorb(seed);
    h.absorb(indexBytes);
    h.finish(0x1f);
    for (unsigned j = 0; j < 256;) {
        uint8_t z;
        h.squeeze({ &z, 1 });
        const unsigned halves[2] = { z & 15u, static_cast<unsigned>(z >> 4) };
        for (unsigned b : halves) {
            // CoeffFromHalfByte (algorithm 15); 205 b >> 10 is b / 5 for b below 15.
            if (j < 256 && eta == 2 && b < 15)
                a[j++] = 2 - static_cast<int32_t>(b - (205 * b >> 10) * 5);
            else if (j < 256 && eta == 4 && b < 9)
                a[j++] = 4 - static_cast<int32_t>(b);
        }
    }
}

// SimpleBitPack and its inverse (algorithms 16 and 18) for values below
// 2^bits; BitPack and BitUnpack are these of b - w.
static void pack(uint8_t* bytes, const Polynomial a, unsigned bits)
{
    uint32_t buffer = 0;
    unsigned filled = 0;
    for (unsigned j = 0; j < 256; ++j) {
        buffer |= static_cast<uint32_t>(a[j]) << filled;
        for (filled += bits; filled >= 8; filled -= 8, buffer >>= 8)
            *bytes++ = static_cast<uint8_t>(buffer);
    }
}

static void unpack(Polynomial a, const uint8_t* bytes, unsigned bits)
{
    uint32_t buffer = 0;
    unsigned filled = 0;
    for (unsigned j = 0; j < 256; ++j) {
        for (; filled < bits; filled += 8)
            buffer |= static_cast<uint32_t>(*bytes++) << filled;
        a[j] = static_cast<int32_t>(buffer & ((1u << bits) - 1));
        buffer >>= bits;
        filled -= bits;
    }
}

// ExpandMask's polynomial (algorithm 34): gamma1 minus (gamma1Bits + 1)-bit
// values from SHAKE256 of rho'' || IntegerToBytes(index, 2).
static void expandMask(Polynomial y, std::span<const uint8_t, 64> seed, unsigned index, unsigned gamma1Bits)
{
    uint8_t bytes[32 * 20];
    const uint8_t indexBytes[2] = { static_cast<uint8_t>(index), static_cast<uint8_t>(index >> 8) };
    Keccak::Sponge h(136);
    h.absorb(seed);
    h.absorb(indexBytes);
    h.finish(0x1f);
    h.squeeze(std::span { bytes }.first(32 * (gamma1Bits + 1)));
    unpack(y, bytes, gamma1Bits + 1);
    for (unsigned j = 0; j < 256; ++j)
        y[j] = (1 << gamma1Bits) - y[j];
    zeroize(bytes);
}

// Whether some coefficient is bound or more in absolute value, in constant
// time but for the result.
static bool exceeds(const Polynomial a, int32_t bound)
{
    int32_t below = 0;
    for (unsigned j = 0; j < 256; ++j) {
        int32_t magnitude = a[j] - ((a[j] >> 31) & 2 * a[j]);
        below |= bound - 1 - magnitude;
    }
    return below < 0;
}

// Decompose (algorithm 36) of r from 0 to q - 1, as the reference code does
// it, without branches on r: returns r1 (HighBits) and sets low to r0.
static int32_t decompose(int32_t& low, int32_t r, int32_t gamma2)
{
    int32_t high = (r + 127) >> 7;
    if (gamma2 == (q - 1) / 32) {
        high = ((high * 1025 + (1 << 21)) >> 22) & 15;
    } else {
        high = (high * 11275 + (1 << 23)) >> 24;
        high ^= ((43 - high) >> 31) & high;
    }
    low = r - high * 2 * gamma2;
    low -= (((q - 1) / 2 - low) >> 31) & q;
    return high;
}

// UseHint (algorithm 40).
static int32_t useHint(int32_t r, bool hint, int32_t gamma2)
{
    int32_t low;
    int32_t high = decompose(low, r, gamma2);
    // m = (q - 1) / (2 gamma2).
    int32_t m = gamma2 == (q - 1) / 88 ? 44 : 16;
    if (!hint)
        return high;
    if (low > 0)
        return high + 1 == m ? 0 : high + 1;
    return high ? high - 1 : m - 1;
}

// SampleInBall (algorithm 29): c with tau coefficients of 1 or -1, from
// SHAKE256 of c-tilde.
static void sampleInBall(int8_t c[256], std::span<const uint8_t> seed, unsigned tau)
{
    Keccak::Sponge h(136);
    h.absorb(seed);
    h.finish(0x1f);
    uint8_t signBytes[8];
    h.squeeze(signBytes);
    uint64_t signs = 0;
    for (unsigned i = 0; i < 8; ++i)
        signs |= static_cast<uint64_t>(signBytes[i]) << (8 * i);
    memset(c, 0, 256);
    for (unsigned i = 256 - tau; i < 256; ++i, signs >>= 1) {
        uint8_t j;
        do
            h.squeeze({ &j, 1 });
        while (j > i);
        c[i] = c[j];
        c[j] = static_cast<int8_t>(1 - 2 * static_cast<int>(signs & 1));
    }
}

// c s in Z[X] / (X^256 + 1), exactly: with c sparse, this replaces NTT^-1(c-hat
// s-hat). c is public: the signature has it, or it belongs to a rejected
// attempt, which the reference code too samples in variable time.
static void multiplyChallenge(Polynomial product, const int8_t c[256], const SmallPolynomial s)
{
    memset(product, 0, sizeof(Polynomial));
    for (unsigned i = 0; i < 256; ++i) {
        if (!c[i])
            continue;
        int32_t sign = c[i];
        for (unsigned j = 0; j < 256 - i; ++j)
            product[i + j] += sign * s[j];
        for (unsigned j = 256 - i; j < 256; ++j)
            product[i + j - 256] -= sign * s[j];
    }
}

// What signing takes from ML-DSA.KeyGen_internal (algorithm 6): FIPS 204's
// private key, but s1, s2 and t0 unpacked and not in the NTT domain.
struct SecretKey {
    uint8_t rho[32];
    uint8_t key[32];
    uint8_t tr[64];
    SmallPolynomial s1[maximumL];
    SmallPolynomial s2[maximumK];
    SmallPolynomial t0[maximumK];
};

// ML-DSA.KeyGen_internal: with publicKey, the public key; with secret, the
// other parts.
static void generateKey(const Rank& rank, uint8_t* publicKey, std::span<const uint8_t, 32> seed, SecretKey* secret)
{
    // (rho, rho', K) = H(xi || k || l, 128).
    uint8_t seeds[128];
    const uint8_t dimensions[2] = { static_cast<uint8_t>(rank.k), static_cast<uint8_t>(rank.l) };
    Keccak::Sponge h(136);
    h.absorb(seed);
    h.absorb(dimensions);
    h.finish(0x1f);
    h.squeeze(seeds);
    auto rho = std::span { seeds }.first<32>();
    auto secretSeed = std::span { seeds }.subspan<32, 64>();

    // entry holds entries of A-hat, then s2[i].
    Polynomial s1[maximumL], t, entry;
    for (unsigned j = 0; j < rank.l; ++j) {
        sampleBounded(s1[j], secretSeed, j, rank.eta);
        for (unsigned n = 0; secret && n < 256; ++n)
            secret->s1[j][n] = static_cast<int16_t>(s1[j][n]);
        ntt(s1[j]);
    }
    // t = NTT^-1(A-hat NTT(s1)) + s2 = t1 2^d + t0 (Power2Round, algorithm 35);
    // pk = rho || t1 packed, and tr = H(pk, 64).
    Keccak::Sponge publicKeyHash(136);
    uint8_t row[320];
    if (publicKey)
        memcpy(publicKey, rho.data(), 32);
    if (secret)
        publicKeyHash.absorb(rho);
    for (unsigned i = 0; i < rank.k; ++i) {
        memset(t, 0, sizeof(t));
        for (unsigned j = 0; j < rank.l; ++j) {
            sampleUniform(entry, rho, j, i);
            multiplyAdd(t, entry, s1[j]);
        }
        inverseNTT(t);
        sampleBounded(entry, secretSeed, rank.l + i, rank.eta);
        for (unsigned n = 0; n < 256; ++n) {
            int32_t value = freeze(t[n] + entry[n]);
            t[n] = (value + (1 << 12) - 1) >> 13;
            if (secret) {
                secret->s2[i][n] = static_cast<int16_t>(entry[n]);
                secret->t0[i][n] = static_cast<int16_t>(value - (t[n] << 13));
            }
        }
        pack(row, t, 10);
        if (publicKey)
            memcpy(publicKey + 32 + 320 * i, row, 320);
        if (secret)
            publicKeyHash.absorb(row);
    }
    if (secret) {
        memcpy(secret->rho, rho.data(), 32);
        memcpy(secret->key, seeds + 96, 32);
        publicKeyHash.finish(0x1f);
        publicKeyHash.squeeze(secret->tr);
    }
    zeroize(seeds, s1, t, entry);
}

// The loop of ML-DSA.Sign_internal (algorithm 7): y a polynomial at a time,
// made again for z, and the rejection checks a polynomial at a time.
static void signWithKey(const Rank& rank, std::span<uint8_t> signature, const SecretKey& secret, std::span<const uint8_t> message, std::span<const uint8_t> context, std::span<const uint8_t, randomnessSize> randomness)
{
    // mu = H(tr || M', 64) for pure ML-DSA's M' = 0 || |ctx| || ctx || M
    // (algorithm 2), and rho'' = H(K || rnd || mu, 64).
    uint8_t mu[64];
    uint8_t maskSeed[64];
    const uint8_t prefix[2] = { 0, static_cast<uint8_t>(context.size()) };
    {
        Keccak::Sponge h(136);
        h.absorb(secret.tr);
        h.absorb(prefix);
        h.absorb(context);
        h.absorb(message);
        h.finish(0x1f);
        h.squeeze(mu);
    }
    {
        Keccak::Sponge h(136);
        h.absorb(secret.key);
        h.absorb(randomness);
        h.absorb(mu);
        h.finish(0x1f);
        h.squeeze(maskSeed);
    }

    // sigEncode (algorithm 26): c-tilde, then BitPack(z, gamma1 - 1, gamma1),
    // then HintBitPack(h).
    int32_t gamma1 = 1 << rank.gamma1Bits;
    unsigned zBits = rank.gamma1Bits + 1;
    unsigned w1Bits = rank.gamma2 == (q - 1) / 88 ? 6 : 4;
    auto challenge = signature.first(rank.challengeSize);
    uint8_t* zBytes = signature.data() + rank.challengeSize;
    uint8_t* hints = zBytes + 32 * zBits * rank.l;

    Polynomial w[maximumK], y, product;
    uint32_t hintBits[maximumK][8];
    int8_t c[256];
    uint8_t w1Bytes[32 * 6];
    for (unsigned kappa = 0;; kappa += rank.l) {
        // w = NTT^-1(A-hat NTT(y)), a column of A-hat at a time; c-tilde =
        // H(mu || w1Encode(HighBits(w))).
        memset(w, 0, sizeof(w));
        for (unsigned j = 0; j < rank.l; ++j) {
            expandMask(y, maskSeed, kappa + j, rank.gamma1Bits);
            ntt(y);
            for (unsigned i = 0; i < rank.k; ++i) {
                sampleUniform(product, secret.rho, j, i);
                multiplyAdd(w[i], product, y);
            }
        }
        Keccak::Sponge h(136);
        h.absorb(mu);
        for (unsigned i = 0; i < rank.k; ++i) {
            inverseNTT(w[i]);
            for (unsigned n = 0; n < 256; ++n) {
                int32_t low;
                w[i][n] = freeze(w[i][n]);
                product[n] = decompose(low, w[i][n], rank.gamma2);
            }
            pack(w1Bytes, product, w1Bits);
            h.absorb(std::span { w1Bytes }.first(32 * w1Bits));
        }
        h.finish(0x1f);
        h.squeeze(challenge);
        sampleInBall(c, challenge, rank.tau);

        // z = y + c s1, below gamma1 - beta. A later attempt writes over the
        // z of a rejected one.
        bool rejected = false;
        for (unsigned j = 0; j < rank.l && !rejected; ++j) {
            expandMask(y, maskSeed, kappa + j, rank.gamma1Bits);
            multiplyChallenge(product, c, secret.s1[j]);
            for (unsigned n = 0; n < 256; ++n)
                y[n] += product[n];
            if ((rejected = exceeds(y, gamma1 - rank.beta)))
                break;
            for (unsigned n = 0; n < 256; ++n)
                y[n] = gamma1 - y[n];
            pack(zBytes + 32 * zBits * j, y, zBits);
        }

        // LowBits(w - c s2) below gamma2 - beta, c t0 below gamma2, and at
        // most omega hints MakeHint(-c t0, w - c s2 + c t0), a bit each.
        unsigned hintCount = 0;
        memset(hintBits, 0, sizeof(hintBits));
        for (unsigned i = 0; i < rank.k && !rejected; ++i) {
            multiplyChallenge(product, c, secret.s2[i]);
            for (unsigned n = 0; n < 256; ++n) {
                w[i][n] = freeze(w[i][n] - product[n]);
                decompose(product[n], w[i][n], rank.gamma2);
            }
            if ((rejected = exceeds(product, rank.gamma2 - rank.beta)))
                break;
            multiplyChallenge(product, c, secret.t0[i]);
            rejected = exceeds(product, rank.gamma2);
            for (unsigned n = 0; n < 256; ++n) {
                int32_t low;
                uint32_t hint = decompose(low, w[i][n], rank.gamma2) != decompose(low, freeze(w[i][n] + product[n]), rank.gamma2);
                hintBits[i][n / 32] |= hint << (n % 32);
                hintCount += hint;
            }
            rejected |= hintCount > rank.omega;
        }
        if (!rejected)
            break;
    }

    // HintBitPack (algorithm 20), of the accepted hints only.
    unsigned index = 0;
    memset(hints, 0, rank.omega + rank.k);
    for (unsigned i = 0; i < rank.k; ++i) {
        for (unsigned n = 0; n < 256; ++n) {
            if ((hintBits[i][n / 32] >> (n % 32)) & 1)
                hints[index++] = static_cast<uint8_t>(n);
        }
        hints[rank.omega + i] = static_cast<uint8_t>(index);
    }
    zeroize(maskSeed, w, y, product, hintBits);
}

size_t publicKeySize(Parameters parameters)
{
    return 32 + 320 * rank(parameters).k;
}

size_t signatureSize(Parameters parameters)
{
    auto r = rank(parameters);
    return r.challengeSize + 32 * (r.gamma1Bits + 1) * r.l + r.omega + r.k;
}

void publicKeyFromSeed(Parameters parameters, std::span<uint8_t> publicKey, std::span<const uint8_t, seedSize> seed)
{
    if (publicKey.size() == publicKeySize(parameters))
        generateKey(rank(parameters), publicKey.data(), seed, nullptr);
}

void sign(Parameters parameters, std::span<uint8_t> signature, std::span<const uint8_t, seedSize> seed, std::span<const uint8_t> message, std::span<const uint8_t> context, std::span<const uint8_t, randomnessSize> randomness)
{
    if (signature.size() != signatureSize(parameters) || context.size() > 255)
        return;
    auto r = rank(parameters);
    SecretKey secret;
    generateKey(r, nullptr, seed, &secret);
    signWithKey(r, signature, secret, message, context, randomness);
    zeroize(secret);
}

bool verify(Parameters parameters, std::span<const uint8_t> signature, std::span<const uint8_t> publicKey, std::span<const uint8_t> message, std::span<const uint8_t> context)
{
    if (signature.size() != signatureSize(parameters) || publicKey.size() != publicKeySize(parameters) || context.size() > 255)
        return false;
    auto r = rank(parameters);
    int32_t gamma1 = 1 << r.gamma1Bits;
    unsigned zBits = r.gamma1Bits + 1;
    unsigned w1Bits = r.gamma2 == (q - 1) / 88 ? 6 : 4;
    const uint8_t* zBytes = signature.data() + r.challengeSize;
    const uint8_t* hints = zBytes + 32 * zBits * r.l;

    // HintBitUnpack (algorithm 21): positions increase within a polynomial,
    // and the unused ones are zero.
    unsigned index = 0;
    for (unsigned i = 0; i < r.k; ++i) {
        unsigned end = hints[r.omega + i];
        if (end < index || end > r.omega)
            return false;
        for (unsigned first = index; index < end; ++index) {
            if (index > first && hints[index - 1] >= hints[index])
                return false;
        }
    }
    for (; index < r.omega; ++index) {
        if (hints[index])
            return false;
    }

    Polynomial z[maximumL], sum, product;
    for (unsigned j = 0; j < r.l; ++j) {
        unpack(z[j], zBytes + 32 * zBits * j, zBits);
        for (unsigned n = 0; n < 256; ++n)
            z[j][n] = gamma1 - z[j][n];
        if (exceeds(z[j], gamma1 - r.beta))
            return false;
        ntt(z[j]);
    }

    // mu = H(H(pk, 64) || M', 64).
    uint8_t mu[64];
    Keccak::shake(256, mu, publicKey);
    const uint8_t prefix[2] = { 0, static_cast<uint8_t>(context.size()) };
    Keccak::Sponge h(136);
    h.absorb(mu);
    h.absorb(prefix);
    h.absorb(context);
    h.absorb(message);
    h.finish(0x1f);
    h.squeeze(mu);

    // w1 = UseHint(h, NTT^-1(A-hat NTT(z)) - c t1 2^d); c-tilde should be
    // H(mu || w1Encode(w1)).
    int8_t c[256];
    sampleInBall(c, signature.first(r.challengeSize), r.tau);
    auto rho = publicKey.first<32>();
    Keccak::Sponge check(136);
    check.absorb(mu);
    SmallPolynomial t1;
    uint8_t w1Bytes[32 * 6];
    index = 0;
    for (unsigned i = 0; i < r.k; ++i) {
        memset(sum, 0, sizeof(sum));
        for (unsigned j = 0; j < r.l; ++j) {
            sampleUniform(product, rho, j, i);
            multiplyAdd(sum, product, z[j]);
        }
        inverseNTT(sum);
        unpack(product, publicKey.data() + 32 + 320 * i, 10);
        for (unsigned n = 0; n < 256; ++n)
            t1[n] = static_cast<int16_t>(product[n]);
        multiplyChallenge(product, c, t1);
        unsigned end = hints[r.omega + i];
        for (unsigned n = 0; n < 256; ++n) {
            bool hint = index < end && hints[index] == n;
            index += hint;
            sum[n] = useHint(freeze(sum[n] - product[n] * (1 << 13)), hint, r.gamma2);
        }
        pack(w1Bytes, sum, w1Bits);
        check.absorb(std::span { w1Bytes }.first(32 * w1Bits));
    }
    check.finish(0x1f);
    uint8_t challenge[64];
    check.squeeze(std::span { challenge }.first(r.challengeSize));
    return !memcmp(challenge, signature.data(), r.challengeSize);
}

} // namespace WebCore::MLDSA
