#include "config.h"
#include "MLKEMSOS2.h"

#include "KeccakSOS2.h"

#ifndef MBEDTLS_CONFIG_FILE
#define MBEDTLS_CONFIG_FILE "sos2/mbedtls_config.h"
#endif
#include <array>
#include <cstring>
#include <mbedtls/platform_util.h>

namespace WebCore::MLKEM {

static constexpr uint32_t q = 3329;
static constexpr unsigned maximumRank = 4;

// A polynomial of R_q or of its NTT domain T_q, coefficients from 0 to q - 1.
using Polynomial = uint16_t[256];

// FIPS 203's parameter sets (table 2); eta2 is 2 in all of them.
struct Rank {
    unsigned k;
    unsigned eta1;
    unsigned du;
    unsigned dv;
};

static Rank rank(Parameters parameters)
{
    switch (parameters) {
    case Parameters::MLKEM512:
        return { 2, 3, 10, 4 };
    case Parameters::MLKEM768:
        return { 3, 2, 10, 4 };
    case Parameters::MLKEM1024:
        break;
    }
    return { 4, 2, 11, 5 };
}

// zeta^BitRev7(i) for zeta = 17, the 256th root of unity mod q (appendix A).
static constexpr auto zetas = [] {
    std::array<uint16_t, 128> table { };
    for (unsigned i = 0; i < 128; ++i) {
        unsigned exponent = 0;
        for (unsigned bit = 0; bit < 7; ++bit)
            exponent |= ((i >> bit) & 1) << (6 - bit);
        uint32_t power = 1;
        for (unsigned j = 0; j < exponent; ++j)
            power = power * 17 % q;
        table[i] = power;
    }
    return table;
}();

template<typename... Secrets>
static void zeroize(Secrets&... secrets)
{
    (mbedtls_platform_zeroize(&secrets, sizeof(secrets)), ...);
}

// floor(x / q), with a multiply: the compiler may turn a division by q into a
// divide instruction, which some ARM cores time by its operands. 1290167 is
// 2^32 / q rounded down, which makes the first quotient exact or one short.
static uint32_t divideByQ(uint32_t x)
{
    uint32_t quotient = static_cast<uint32_t>((static_cast<uint64_t>(x) * 1290167) >> 32);
    uint32_t remainder = x - quotient * q;
    return quotient + ((q - 1 - remainder) >> 31);
}

static uint16_t reduce(uint32_t x)
{
    return x - divideByQ(x) * q;
}

// x mod q for x below 2q.
static uint16_t subtractQ(uint32_t x)
{
    x -= q;
    return x + (q & (0 - (x >> 31)));
}

// NTT and NTT^-1 (algorithms 9 and 10).
static void ntt(Polynomial f)
{
    unsigned i = 1;
    for (unsigned length = 128; length >= 2; length /= 2) {
        for (unsigned start = 0; start < 256; start += 2 * length) {
            uint32_t zeta = zetas[i++];
            for (unsigned j = start; j < start + length; ++j) {
                uint16_t t = reduce(zeta * f[j + length]);
                f[j + length] = subtractQ(f[j] + q - t);
                f[j] = subtractQ(f[j] + t);
            }
        }
    }
}

static void inverseNTT(Polynomial f)
{
    unsigned i = 127;
    for (unsigned length = 2; length <= 128; length *= 2) {
        for (unsigned start = 0; start < 256; start += 2 * length) {
            uint32_t zeta = zetas[i--];
            for (unsigned j = start; j < start + length; ++j) {
                uint16_t t = f[j];
                f[j] = subtractQ(t + f[j + length]);
                f[j + length] = reduce(zeta * (f[j + length] + q - t));
            }
        }
    }
    // 3303 is 128^-1 mod q.
    for (unsigned j = 0; j < 256; ++j)
        f[j] = reduce(f[j] * 3303u);
}

// sum += f g in T_q (MultiplyNTTs and BaseCaseMultiply, algorithms 11 and
// 12). The gammas zeta^(2 BitRev7(i) + 1) are zetas[64 + i / 2], negated for
// odd i.
static void multiplyAdd(Polynomial sum, const Polynomial f, const Polynomial g)
{
    for (unsigned i = 0; i < 128; ++i) {
        uint32_t gamma = zetas[64 + i / 2];
        if (i & 1)
            gamma = q - gamma;
        uint32_t a0 = f[2 * i], a1 = f[2 * i + 1], b0 = g[2 * i], b1 = g[2 * i + 1];
        sum[2 * i] = reduce(sum[2 * i] + a0 * b0 + reduce(a1 * b1) * gamma);
        sum[2 * i + 1] = reduce(sum[2 * i + 1] + a0 * b1 + a1 * b0);
    }
}

static void add(Polynomial sum, const Polynomial f)
{
    for (unsigned i = 0; i < 256; ++i)
        sum[i] = subtractQ(sum[i] + f[i]);
}

// SampleNTT (algorithm 7): an entry of A-hat, from SHAKE128 of rho || first || second.
static void sampleNTT(Polynomial f, std::span<const uint8_t, 32> rho, uint8_t first, uint8_t second)
{
    Keccak::Sponge xof(168);
    const uint8_t indices[2] = { first, second };
    xof.absorb(rho);
    xof.absorb(indices);
    xof.finish(0x1f);
    for (unsigned j = 0; j < 256;) {
        uint8_t c[3];
        xof.squeeze(c);
        uint16_t d1 = c[0] | (c[1] & 15) << 8;
        uint16_t d2 = c[1] >> 4 | c[2] << 4;
        if (d1 < q)
            f[j++] = d1;
        if (d2 < q && j < 256)
            f[j++] = d2;
    }
}

// SamplePolyCBD_eta (algorithm 8) of PRF_eta(seed, counter), SHAKE256 of seed
// || counter.
static void sampleCBD(Polynomial f, std::span<const uint8_t, 32> seed, uint8_t counter, unsigned eta)
{
    uint8_t bytes[64 * 3];
    Keccak::Sponge prf(136);
    prf.absorb(seed);
    prf.absorb({ &counter, 1 });
    prf.finish(0x1f);
    prf.squeeze(std::span { bytes }.first(64 * eta));
    for (unsigned i = 0; i < 256; ++i) {
        uint32_t x = 0;
        uint32_t y = 0;
        for (unsigned j = 0; j < eta; ++j) {
            unsigned bit = 2 * i * eta + j;
            x += (bytes[bit / 8] >> (bit % 8)) & 1;
            bit += eta;
            y += (bytes[bit / 8] >> (bit % 8)) & 1;
        }
        f[i] = subtractQ(x + q - y);
    }
    zeroize(bytes);
}

// ByteEncode_d and ByteDecode_d (algorithms 5 and 6), 32 d bytes, for values
// below 2^d. ByteDecode_12 is left unreduced: callers check or need no check.
static void encode(uint8_t* bytes, const Polynomial f, unsigned d)
{
    uint32_t buffer = 0;
    unsigned bits = 0;
    for (unsigned i = 0; i < 256; ++i) {
        buffer |= static_cast<uint32_t>(f[i]) << bits;
        for (bits += d; bits >= 8; bits -= 8, buffer >>= 8)
            *bytes++ = static_cast<uint8_t>(buffer);
    }
}

static void decode(Polynomial f, const uint8_t* bytes, unsigned d)
{
    uint32_t buffer = 0;
    unsigned bits = 0;
    for (unsigned i = 0; i < 256; ++i) {
        for (; bits < d; bits += 8)
            buffer |= static_cast<uint32_t>(*bytes++) << bits;
        f[i] = buffer & ((1 << d) - 1);
        buffer >>= d;
        bits -= d;
    }
}

// Compress_d then ByteEncode_d; Decompress_d after ByteDecode_d (4.7).
static void compressAndEncode(uint8_t* bytes, Polynomial f, unsigned d)
{
    for (unsigned i = 0; i < 256; ++i)
        f[i] = divideByQ((static_cast<uint32_t>(f[i]) << d) + q / 2) & ((1 << d) - 1);
    encode(bytes, f, d);
}

static void decodeAndDecompress(Polynomial f, const uint8_t* bytes, unsigned d)
{
    decode(f, bytes, d);
    for (unsigned i = 0; i < 256; ++i)
        f[i] = (f[i] * q + (1 << (d - 1))) >> d;
}

// K-PKE.KeyGen (algorithm 13): the public key from d, and s-hat.
static void generateKey(const Rank& rank, uint8_t* publicKey, Polynomial secret[maximumRank], std::span<const uint8_t, 32> d)
{
    uint8_t input[33];
    uint8_t seeds[64];
    memcpy(input, d.data(), 32);
    input[32] = rank.k;
    Keccak::sha3(seeds, input);
    auto rho = std::span { seeds }.first<32>();
    auto sigma = std::span { seeds }.last<32>();
    for (unsigned i = 0; i < rank.k; ++i) {
        sampleCBD(secret[i], sigma, i, rank.eta1);
        ntt(secret[i]);
    }
    Polynomial t, entry;
    for (unsigned i = 0; i < rank.k; ++i) {
        // t-hat = A-hat s-hat + e-hat, A-hat[i, j] from rho || j || i.
        sampleCBD(t, sigma, rank.k + i, rank.eta1);
        ntt(t);
        for (unsigned j = 0; j < rank.k; ++j) {
            sampleNTT(entry, rho, j, i);
            multiplyAdd(t, entry, secret[j]);
        }
        encode(publicKey + 384 * i, t, 12);
    }
    memcpy(publicKey + 384 * rank.k, rho.data(), 32);
    zeroize(input, seeds, t);
}

// K-PKE.Encrypt (algorithm 14) of message under a checked public key.
static void encrypt(const Rank& rank, uint8_t* ciphertext, const uint8_t* publicKey, const uint8_t* message, std::span<const uint8_t, 32> randomness)
{
    Polynomial y[maximumRank], sum, entry;
    auto rho = std::span<const uint8_t, 32> { publicKey + 384 * rank.k, 32 };
    for (unsigned i = 0; i < rank.k; ++i) {
        sampleCBD(y[i], randomness, i, rank.eta1);
        ntt(y[i]);
    }
    // u = NTT^-1(A-hat^T y-hat) + e1, A-hat^T[i, j] from rho || i || j.
    for (unsigned i = 0; i < rank.k; ++i) {
        memset(sum, 0, sizeof(sum));
        for (unsigned j = 0; j < rank.k; ++j) {
            sampleNTT(entry, rho, i, j);
            multiplyAdd(sum, entry, y[j]);
        }
        inverseNTT(sum);
        sampleCBD(entry, randomness, rank.k + i, 2);
        add(sum, entry);
        compressAndEncode(ciphertext + 32 * rank.du * i, sum, rank.du);
    }
    // v = NTT^-1(t-hat^T y-hat) + e2 + Decompress_1(m).
    memset(sum, 0, sizeof(sum));
    for (unsigned j = 0; j < rank.k; ++j) {
        decode(entry, publicKey + 384 * j, 12);
        multiplyAdd(sum, entry, y[j]);
    }
    inverseNTT(sum);
    sampleCBD(entry, randomness, 2 * rank.k, 2);
    add(sum, entry);
    for (unsigned i = 0; i < 256; ++i)
        sum[i] = subtractQ(sum[i] + ((message[i / 8] >> (i % 8)) & 1u) * ((q + 1) / 2));
    compressAndEncode(ciphertext + 32 * rank.du * rank.k, sum, rank.dv);
    zeroize(y, sum, entry);
}

// K-PKE.Decrypt (algorithm 15).
static void decrypt(const Rank& rank, uint8_t* message, const Polynomial secret[maximumRank], const uint8_t* ciphertext)
{
    Polynomial w { }, u;
    for (unsigned i = 0; i < rank.k; ++i) {
        decodeAndDecompress(u, ciphertext + 32 * rank.du * i, rank.du);
        ntt(u);
        multiplyAdd(w, secret[i], u);
    }
    inverseNTT(w);
    decodeAndDecompress(u, ciphertext + 32 * rank.du * rank.k, rank.dv);
    memset(message, 0, 32);
    for (unsigned i = 0; i < 256; ++i) {
        uint32_t bit = divideByQ((static_cast<uint32_t>(subtractQ(u[i] + q - w[i])) << 1) + q / 2) & 1;
        message[i / 8] |= bit << (i % 8);
    }
    zeroize(w, u);
}

size_t publicKeySize(Parameters parameters)
{
    return 384 * rank(parameters).k + 32;
}

size_t ciphertextSize(Parameters parameters)
{
    auto r = rank(parameters);
    return 32 * (r.du * r.k + r.dv);
}

void publicKeyFromSeed(Parameters parameters, std::span<uint8_t> publicKey, std::span<const uint8_t, seedSize> seed)
{
    if (publicKey.size() != publicKeySize(parameters))
        return;
    Polynomial secret[maximumRank];
    generateKey(rank(parameters), publicKey.data(), secret, seed.first<32>());
    zeroize(secret);
}

bool publicKeyValid(Parameters parameters, std::span<const uint8_t> publicKey)
{
    if (publicKey.size() != publicKeySize(parameters))
        return false;
    for (size_t i = 0; i + 32 < publicKey.size(); i += 3) {
        if (static_cast<uint32_t>(publicKey[i] | (publicKey[i + 1] & 15) << 8) >= q || static_cast<uint32_t>(publicKey[i + 1] >> 4 | publicKey[i + 2] << 4) >= q)
            return false;
    }
    return true;
}

bool encapsulate(Parameters parameters, std::span<uint8_t> ciphertext, std::span<uint8_t, sharedSecretSize> sharedSecret, std::span<const uint8_t> publicKey, std::span<const uint8_t, randomnessSize> randomness)
{
    if (!publicKeyValid(parameters, publicKey) || ciphertext.size() != ciphertextSize(parameters))
        return false;
    // (K, r) = G(m || H(ek)).
    uint8_t input[64];
    uint8_t keyAndRandomness[64];
    memcpy(input, randomness.data(), 32);
    Keccak::sha3(std::span { input }.last<32>(), publicKey);
    Keccak::sha3(keyAndRandomness, input);
    encrypt(rank(parameters), ciphertext.data(), publicKey.data(), input, std::span { keyAndRandomness }.last<32>());
    memcpy(sharedSecret.data(), keyAndRandomness, 32);
    zeroize(input, keyAndRandomness);
    return true;
}

bool decapsulate(Parameters parameters, std::span<uint8_t, sharedSecretSize> sharedSecret, std::span<const uint8_t, seedSize> seed, std::span<const uint8_t> ciphertext)
{
    if (ciphertext.size() != ciphertextSize(parameters))
        return false;
    auto r = rank(parameters);
    Polynomial secret[maximumRank];
    uint8_t publicKey[384 * maximumRank + 32];
    generateKey(r, publicKey, secret, seed.first<32>());

    // (K', r') = G(m' || H(ek)), and K-bar = J(z || c).
    uint8_t input[64];
    uint8_t keyAndRandomness[64];
    uint8_t rejectionKey[32];
    decrypt(r, input, secret, ciphertext.data());
    Keccak::sha3(std::span { input }.last<32>(), std::span { publicKey }.first(384 * r.k + 32));
    Keccak::sha3(keyAndRandomness, input);
    Keccak::Sponge j(136);
    j.absorb(seed.last<32>());
    j.absorb(ciphertext);
    j.finish(0x1f);
    j.squeeze(rejectionKey);

    uint8_t reencrypted[32 * (11 * maximumRank + 5)];
    encrypt(r, reencrypted, publicKey, input, std::span { keyAndRandomness }.last<32>());
    uint32_t difference = 0;
    for (size_t i = 0; i < ciphertext.size(); ++i)
        difference |= reencrypted[i] ^ ciphertext[i];
    // 0xff when the ciphertexts match: volatile keeps it a mask, not a branch.
    volatile uint8_t keep = static_cast<uint8_t>((difference - 1) >> 8);
    for (size_t i = 0; i < sharedSecretSize; ++i)
        sharedSecret[i] = (keyAndRandomness[i] & keep) | (rejectionKey[i] & ~keep);
    zeroize(secret, input, keyAndRandomness, rejectionKey, reencrypted);
    return true;
}

} // namespace WebCore::MLKEM
