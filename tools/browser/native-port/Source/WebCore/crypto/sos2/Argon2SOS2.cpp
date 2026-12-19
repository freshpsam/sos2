#include "config.h"
#include "Argon2SOS2.h"

#ifndef MBEDTLS_CONFIG_FILE
#define MBEDTLS_CONFIG_FILE "sos2/mbedtls_config.h"
#endif
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <mbedtls/platform_util.h>

namespace WebCore::Argon2 {

// A 1 KiB block of Argon2's memory as 128 64-bit words.
struct Block {
    uint64_t v[128];
};

// Each lane is cut into four slices; one lane's segment of a slice references
// no other lane's segment of the same slice.
static constexpr uint32_t slicesPerLane = 4;

static constexpr uint64_t blake2bIV[8] = {
    0x6a09e667f3bcc908, 0xbb67ae8584caa73b, 0x3c6ef372fe94f82b, 0xa54ff53a5f1d36f1,
    0x510e527fade682d1, 0x9b05688c2b3e6c1f, 0x1f83d9abfb41bd6b, 0x5be0cd19137e2179,
};

// The message word order of BLAKE2b's rounds; rounds 10 and 11 reuse the first two.
static constexpr uint8_t blake2bSigma[10][16] = {
    { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 },
    { 14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3 },
    { 11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4 },
    { 7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8 },
    { 9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13 },
    { 2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9 },
    { 12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11 },
    { 13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10 },
    { 6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5 },
    { 10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0 },
};

static void store32(uint8_t* bytes, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i)
        bytes[i] = static_cast<uint8_t>(value >> 8 * i);
}

static uint64_t load64(const uint8_t* bytes)
{
    uint64_t value = 0;
    for (unsigned i = 8; i--;)
        value = value << 8 | bytes[i];
    return value;
}

static void store64(uint8_t* bytes, uint64_t value)
{
    for (unsigned i = 0; i < 8; ++i)
        bytes[i] = static_cast<uint8_t>(value >> 8 * i);
}

static bool fitsIn32Bits(size_t value)
{
    return value == static_cast<uint32_t>(value);
}

static uint64_t rotateRight(uint64_t value, unsigned bits)
{
    return value >> bits | value << (64 - bits);
}

// Argon2's sums (BlaMka) also add twice the product of the operands' low halves.
template<bool blaMka>
static uint64_t sum(uint64_t a, uint64_t b)
{
    uint64_t product = blaMka ? static_cast<uint64_t>(static_cast<uint32_t>(a)) * static_cast<uint32_t>(b) : 0;
    return a + b + 2 * product;
}

// BLAKE2b's G (RFC 7693 section 3.1) on the words a, b, c and d of v, adding
// the message words x and y; Argon2's (RFC 9106 section 3.6) adds none.
// Inlined, its words can stay in registers.
template<bool blaMka>
static inline void mix(uint64_t* v, unsigned a, unsigned b, unsigned c, unsigned d, uint64_t x, uint64_t y)
{
    v[a] = sum<blaMka>(v[a], v[b]) + x;
    v[d] = rotateRight(v[d] ^ v[a], 32);
    v[c] = sum<blaMka>(v[c], v[d]);
    v[b] = rotateRight(v[b] ^ v[c], 24);
    v[a] = sum<blaMka>(v[a], v[b]) + y;
    v[d] = rotateRight(v[d] ^ v[a], 16);
    v[c] = sum<blaMka>(v[c], v[d]);
    v[b] = rotateRight(v[b] ^ v[c], 63);
}

// One round on the 16 words of v: G on the columns, then on the diagonals.
// BLAKE2b's takes the message words m in the order sigma; Argon2's has none.
template<bool blaMka>
static void blake2Round(uint64_t* v, const uint64_t* m, const uint8_t* sigma)
{
    auto word = [&](unsigned i) -> uint64_t {
        return blaMka ? 0 : m[sigma[i]];
    };
    mix<blaMka>(v, 0, 4, 8, 12, word(0), word(1));
    mix<blaMka>(v, 1, 5, 9, 13, word(2), word(3));
    mix<blaMka>(v, 2, 6, 10, 14, word(4), word(5));
    mix<blaMka>(v, 3, 7, 11, 15, word(6), word(7));
    mix<blaMka>(v, 0, 5, 10, 15, word(8), word(9));
    mix<blaMka>(v, 1, 6, 11, 12, word(10), word(11));
    mix<blaMka>(v, 2, 7, 8, 13, word(12), word(13));
    mix<blaMka>(v, 3, 4, 9, 14, word(14), word(15));
}

// An unkeyed BLAKE2b (RFC 7693) of 1 to 64 bytes, fed in pieces. The last
// block stays in the buffer until blake2bFinish() compresses it as the last.
struct Blake2b {
    uint64_t h[8];
    uint64_t counter; // Argon2's inputs stay far below 2^64 bytes.
    uint8_t buffer[128];
    size_t buffered;
    size_t outputLength;
};

static void blake2bCompress(Blake2b& state, bool last)
{
    uint64_t m[16];
    uint64_t v[16];
    for (unsigned i = 0; i < 16; ++i)
        m[i] = load64(state.buffer + 8 * i);
    for (unsigned i = 0; i < 8; ++i) {
        v[i] = state.h[i];
        v[i + 8] = blake2bIV[i];
    }
    v[12] ^= state.counter;
    if (last)
        v[14] = ~v[14];
    for (unsigned i = 0; i < 12; ++i)
        blake2Round<false>(v, m, blake2bSigma[i % 10]);
    for (unsigned i = 0; i < 8; ++i)
        state.h[i] ^= v[i] ^ v[i + 8];
}

static void blake2bStart(Blake2b& state, size_t outputLength)
{
    std::copy_n(blake2bIV, 8, state.h);
    state.h[0] ^= 0x01010000 ^ outputLength;
    state.counter = 0;
    state.buffered = 0;
    state.outputLength = outputLength;
}

static void blake2bUpdate(Blake2b& state, std::span<const uint8_t> data)
{
    while (!data.empty()) {
        if (state.buffered == sizeof(state.buffer)) {
            state.counter += sizeof(state.buffer);
            blake2bCompress(state, false);
            state.buffered = 0;
        }
        size_t length = std::min(data.size(), sizeof(state.buffer) - state.buffered);
        memcpy(state.buffer + state.buffered, data.data(), length);
        state.buffered += length;
        data = data.subspan(length);
    }
}

static void blake2bUpdate(Blake2b& state, uint32_t value)
{
    uint8_t bytes[4];
    store32(bytes, value);
    blake2bUpdate(state, bytes);
}

// Writes the digest to output, which may be the last input, and wipes the state.
static void blake2bFinish(Blake2b& state, uint8_t* output)
{
    state.counter += state.buffered;
    memset(state.buffer + state.buffered, 0, sizeof(state.buffer) - state.buffered);
    blake2bCompress(state, true);
    uint8_t digest[64];
    for (unsigned i = 0; i < 8; ++i)
        store64(digest + 8 * i, state.h[i]);
    memcpy(output, digest, state.outputLength);
    mbedtls_platform_zeroize(digest, sizeof(digest));
    mbedtls_platform_zeroize(&state, sizeof(state));
}

static void blake2b(std::span<uint8_t> output, std::span<const uint8_t> input)
{
    Blake2b state;
    blake2bStart(state, output.size());
    blake2bUpdate(state, input);
    blake2bFinish(state, output.data());
}

// H' (RFC 9106 section 3.3): BLAKE2b of LE32(output length) || input, chained
// for outputs over 64 bytes, which take the first 32 bytes of each link.
static void hashLong(std::span<uint8_t> output, std::span<const uint8_t> input)
{
    uint8_t link[64];
    Blake2b state;
    blake2bStart(state, std::min<size_t>(output.size(), 64));
    blake2bUpdate(state, static_cast<uint32_t>(output.size()));
    blake2bUpdate(state, input);
    blake2bFinish(state, output.size() <= 64 ? output.data() : link);
    for (size_t offset = 0; output.size() - offset > 64; offset += 32) {
        memcpy(output.data() + offset, link, 32);
        size_t rest = output.size() - offset - 32;
        blake2b(rest > 64 ? std::span<uint8_t>(link) : output.subspan(offset + 32), link);
    }
    mbedtls_platform_zeroize(link, sizeof(link));
}

// The permutation P (RFC 9106 section 3.6) on the 16 words base[0], base[1],
// base[pairStride], base[pairStride + 1], and so on. Unrolled copies let the
// compiler keep v in registers: Argon2 spends its time here.
static void permute(uint64_t* base, size_t pairStride)
{
    uint64_t v[16];
#pragma GCC unroll 16
    for (unsigned i = 0; i < 16; ++i)
        v[i] = base[i / 2 * pairStride + i % 2];
    blake2Round<true>(v, nullptr, nullptr);
#pragma GCC unroll 16
    for (unsigned i = 0; i < 16; ++i)
        base[i / 2 * pairStride + i % 2] = v[i];
}

// The compression function G (RFC 9106 section 3.5) given R = X ^ Y:
// next = P(R) ^ R, XORed into next's old value when accumulate is set. next
// may be R.
static void compress(Block& next, const Block& r, bool accumulate)
{
    Block q = r;
    for (unsigned i = 0; i < 8; ++i)
        permute(q.v + 16 * i, 2);
    for (unsigned i = 0; i < 8; ++i)
        permute(q.v + 2 * i, 16);
    for (unsigned i = 0; i < 128; ++i)
        next.v[i] = (accumulate ? next.v[i] : 0) ^ r.v[i] ^ q.v[i];
    mbedtls_platform_zeroize(&q, sizeof(q));
}

struct Instance {
    Block* memory;
    uint64_t blockCount;
    uint32_t laneLength;
    uint32_t segmentLength;
    uint32_t lanes;
    uint32_t passes;
    Variant variant;
};

// Fills one lane's segment of a slice (RFC 9106 section 3.4).
static void fillSegment(const Instance& instance, uint32_t pass, uint32_t slice, uint32_t lane)
{
    auto& [memory, blockCount, laneLength, segmentLength, lanes, passes, variant] = instance;
    // Argon2i, and Argon2id in the first half of its first pass, take the
    // reference indices from address blocks that depend on no secret.
    bool dataIndependent = variant == Variant::Argon2i || (variant == Variant::Argon2id && !pass && slice < slicesPerLane / 2);
    Block input { };
    Block addresses;
    input.v[0] = pass;
    input.v[1] = lane;
    input.v[2] = slice;
    input.v[3] = blockCount;
    input.v[4] = passes;
    input.v[5] = static_cast<uint64_t>(variant);

    // The first pass computes each lane's first two blocks from H0 instead.
    uint32_t first = !pass && !slice ? 2 : 0;
    Block* laneStart = memory + static_cast<size_t>(lane) * laneLength;
    for (uint32_t index = first; index < segmentLength; ++index) {
        uint32_t column = slice * segmentLength + index;
        const Block& previous = laneStart[(column ? column : laneLength) - 1];
        uint64_t random;
        if (dataIndependent) {
            if (index == first || !(index % 128)) {
                ++input.v[6];
                compress(addresses, input, false);
                compress(addresses, addresses, false);
            }
            random = addresses.v[index % 128];
        } else
            random = previous.v[0];

        // The reference lane comes from the high half of random. The reference
        // area is the blocks finished before this slice (after the first pass:
        // in the other three slices), plus this segment's earlier blocks in its
        // own lane, without the block just before the current one.
        uint32_t referenceLane = !pass && !slice ? lane : static_cast<uint32_t>(random >> 32) % lanes;
        uint32_t areaSize = pass ? laneLength - segmentLength : slice * segmentLength;
        if (referenceLane == lane)
            areaSize += index - 1;
        else if (!index)
            --areaSize;
        // The low half picks a block in the area, its last blocks more often.
        // After the first pass the area starts after this slice, wrapping
        // around the lane (no 64-bit division for 32-bit CPUs).
        uint64_t low = static_cast<uint32_t>(random);
        uint32_t relative = areaSize - 1 - (areaSize * (low * low >> 32) >> 32);
        uint64_t position = (pass ? static_cast<uint64_t>(slice + 1) * segmentLength : 0) + relative;
        if (position >= laneLength)
            position -= laneLength;
        const Block& reference = memory[static_cast<size_t>(referenceLane) * laneLength + position];

        Block r;
        for (unsigned i = 0; i < 128; ++i)
            r.v[i] = previous.v[i] ^ reference.v[i];
        compress(laneStart[column], r, pass);
        mbedtls_platform_zeroize(&r, sizeof(r));
    }
    mbedtls_platform_zeroize(&input, sizeof(input));
    mbedtls_platform_zeroize(&addresses, sizeof(addresses));
}

bool derive(std::span<uint8_t> tag, Variant variant, std::span<const uint8_t> password, std::span<const uint8_t> salt, std::span<const uint8_t> secret, std::span<const uint8_t> associatedData, uint32_t parallelism, uint32_t memoryKiB, uint32_t passes)
{
    if (variant > Variant::Argon2id)
        return false;
    // Cap parameters to prevent unbounded memory or work-queue stalls.
    static constexpr uint32_t maximumParallelism = 16;
    static constexpr uint32_t maximumMemoryKiB = 65536;
    static constexpr uint32_t maximumPasses = 64;
    if (tag.size() < 4 || !fitsIn32Bits(tag.size()) || !parallelism || parallelism > maximumParallelism
        || memoryKiB < 8 * parallelism || memoryKiB > maximumMemoryKiB || !passes || passes > maximumPasses)
        return false;
    for (auto input : { password, salt, secret, associatedData }) {
        if (!fitsIn32Bits(input.size()))
            return false;
    }

    // The memory is rounded down to a whole number of segments.
    uint32_t laneLength = memoryKiB / (slicesPerLane * parallelism) * slicesPerLane;
    size_t blockCount = static_cast<size_t>(laneLength) * parallelism;
    size_t memorySize = blockCount * sizeof(Block);
    if (memorySize / sizeof(Block) != blockCount)
        return false;
    auto* memory = static_cast<Block*>(std::malloc(memorySize));
    if (!memory)
        return false;

    // H0, followed by room for the column and lane of a lane's first blocks.
    uint8_t seed[72];
    Blake2b state;
    blake2bStart(state, 64);
    constexpr uint32_t version = 0x13;
    for (uint32_t value : { parallelism, static_cast<uint32_t>(tag.size()), memoryKiB, passes, version, static_cast<uint32_t>(variant) })
        blake2bUpdate(state, value);
    for (auto input : { password, salt, secret, associatedData }) {
        blake2bUpdate(state, static_cast<uint32_t>(input.size()));
        blake2bUpdate(state, input);
    }
    blake2bFinish(state, seed);

    uint8_t bytes[sizeof(Block)];
    for (uint32_t lane = 0; lane < parallelism; ++lane) {
        for (uint32_t column = 0; column < 2; ++column) {
            store32(seed + 64, column);
            store32(seed + 68, lane);
            hashLong(bytes, seed);
            Block& block = memory[static_cast<size_t>(lane) * laneLength + column];
            for (unsigned i = 0; i < 128; ++i)
                block.v[i] = load64(bytes + 8 * i);
        }
    }

    Instance instance { memory, blockCount, laneLength, laneLength / slicesPerLane, parallelism, passes, variant };
    for (uint32_t pass = 0; pass < passes; ++pass) {
        for (uint32_t slice = 0; slice < slicesPerLane; ++slice) {
            for (uint32_t lane = 0; lane < parallelism; ++lane)
                fillSegment(instance, pass, slice, lane);
        }
    }

    // The tag hashes the XOR of every lane's last block.
    Block& last = memory[laneLength - 1];
    for (uint32_t lane = 1; lane < parallelism; ++lane) {
        const Block& block = memory[static_cast<size_t>(lane) * laneLength + laneLength - 1];
        for (unsigned i = 0; i < 128; ++i)
            last.v[i] ^= block.v[i];
    }
    for (unsigned i = 0; i < 128; ++i)
        store64(bytes + 8 * i, last.v[i]);
    hashLong(tag, bytes);

    mbedtls_platform_zeroize(seed, sizeof(seed));
    mbedtls_platform_zeroize(bytes, sizeof(bytes));
    mbedtls_platform_zeroize(memory, memorySize);
    std::free(memory);
    return true;
}

} // namespace WebCore::Argon2
