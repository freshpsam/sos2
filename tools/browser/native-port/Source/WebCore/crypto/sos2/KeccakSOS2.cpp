#include "config.h"
#include "KeccakSOS2.h"

#ifndef MBEDTLS_CONFIG_FILE
#define MBEDTLS_CONFIG_FILE "sos2/mbedtls_config.h"
#endif
#include <algorithm>
#include <bit>
#include <initializer_list>
#include <mbedtls/platform_util.h>

namespace WebCore::Keccak {

// The sponge reads and writes its lanes in place as bytes, which is their
// little-endian encoding on every SOS2 target.
static_assert(std::endian::native == std::endian::little);

// Round constants set bits only at positions 2^j - 1; bit j here says whether
// position 2^j - 1 is set.
static constexpr uint8_t roundConstantBits[24] = { 0x01, 0x1a, 0x5e, 0x70, 0x1f, 0x21, 0x79, 0x55, 0x0e, 0x0c, 0x35, 0x26, 0x3f, 0x4f, 0x5d, 0x53, 0x52, 0x48, 0x16, 0x66, 0x79, 0x58, 0x21, 0x74 };
// Rho's rotations and pi's lane order, in the order pi walks the lanes from lane 1.
static constexpr uint8_t rotations[24] = { 1, 3, 6, 10, 15, 21, 28, 36, 45, 55, 2, 14, 27, 41, 56, 8, 25, 43, 62, 18, 39, 61, 20, 44 };
static constexpr uint8_t laneOrder[24] = { 10, 7, 11, 17, 18, 3, 5, 16, 8, 21, 24, 4, 15, 23, 19, 13, 12, 2, 20, 14, 22, 9, 6, 1 };

// Keccak-p[1600, rounds]: the last rounds of Keccak-f[1600].
static void permute(uint64_t state[25], unsigned rounds)
{
    for (unsigned round = 24 - rounds; round < 24; ++round) {
        // Theta: each lane takes the parities of the two neighbouring columns.
        uint64_t columns[5];
        for (int x = 0; x < 5; ++x)
            columns[x] = state[x] ^ state[x + 5] ^ state[x + 10] ^ state[x + 15] ^ state[x + 20];
        for (int x = 0; x < 5; ++x) {
            uint64_t theta = columns[(x + 4) % 5] ^ std::rotl(columns[(x + 1) % 5], 1);
            for (int y = 0; y < 25; y += 5)
                state[y + x] ^= theta;
        }

        // Rho and pi: lanes rotate and move.
        uint64_t carried = state[1];
        for (int i = 0; i < 24; ++i) {
            uint64_t next = state[laneOrder[i]];
            state[laneOrder[i]] = std::rotl(carried, rotations[i]);
            carried = next;
        }

        // Chi: the nonlinear step, along each row.
        for (int y = 0; y < 25; y += 5) {
            uint64_t row[5];
            for (int x = 0; x < 5; ++x)
                row[x] = state[y + x];
            for (int x = 0; x < 5; ++x)
                state[y + x] = row[x] ^ (~row[(x + 1) % 5] & row[(x + 2) % 5]);
        }

        // Iota: the round constant.
        for (int j = 0; j < 7; ++j)
            state[0] ^= static_cast<uint64_t>((roundConstantBits[round] >> j) & 1) << ((1 << j) - 1);
    }
}

Sponge::Sponge(size_t rate, unsigned rounds)
    : m_state { }
    , m_rate(rate)
    , m_rounds(rounds)
{
}

Sponge::~Sponge()
{
    mbedtls_platform_zeroize(m_state, sizeof(m_state));
}

void Sponge::absorb(std::span<const uint8_t> data)
{
    auto* bytes = reinterpret_cast<uint8_t*>(m_state);
    for (uint8_t byte : data) {
        bytes[m_offset++] ^= byte;
        if (m_offset == m_rate) {
            permute(m_state, m_rounds);
            m_offset = 0;
        }
    }
}

void Sponge::finish(uint8_t domain)
{
    auto* bytes = reinterpret_cast<uint8_t*>(m_state);
    bytes[m_offset] ^= domain;
    bytes[m_rate - 1] ^= 0x80;
    permute(m_state, m_rounds);
    m_offset = 0;
}

void Sponge::squeeze(std::span<uint8_t> output)
{
    auto* bytes = reinterpret_cast<const uint8_t*>(m_state);
    for (uint8_t& byte : output) {
        if (m_offset == m_rate) {
            permute(m_state, m_rounds);
            m_offset = 0;
        }
        byte = bytes[m_offset++];
    }
}

static size_t rateForSecurity(unsigned securityBits)
{
    return 200 - securityBits / 4;
}

static void hash(std::span<uint8_t> output, std::span<const uint8_t> data, size_t rate, unsigned rounds, uint8_t domain)
{
    Sponge sponge(rate, rounds);
    sponge.absorb(data);
    sponge.finish(domain);
    sponge.squeeze(output);
}

// Writes value as big-endian bytes, at least minimumSize of them, with their
// count first (SP 800-185's left_encode) or last (right_encode; RFC 9861's
// length_encode is right_encode with no minimum), and returns the encoding.
static std::span<const uint8_t> encodeInteger(std::span<uint8_t, 9> buffer, uint64_t value, bool countFirst, unsigned minimumSize = 1)
{
    unsigned size = minimumSize;
    while (size < 8 && value >> (8 * size))
        ++size;
    for (unsigned i = 0; i < size; ++i)
        buffer[countFirst + i] = static_cast<uint8_t>(value >> (8 * (size - 1 - i)));
    buffer[countFirst ? 0 : size] = size;
    return buffer.first(size + 1);
}

// Absorbs bytepad(encode_string(strings[0]) || encode_string(strings[1]) ...,
// rate) from NIST SP 800-185.
static void absorbPaddedStrings(Sponge& sponge, size_t rate, std::initializer_list<std::span<const uint8_t>> strings)
{
    uint8_t buffer[9];
    auto encoding = encodeInteger(buffer, rate, true);
    sponge.absorb(encoding);
    size_t size = encoding.size();
    for (auto string : strings) {
        encoding = encodeInteger(buffer, 8 * static_cast<uint64_t>(string.size()), true);
        sponge.absorb(encoding);
        sponge.absorb(string);
        size += encoding.size() + string.size();
    }
    static constexpr uint8_t zero = 0;
    for (; size % rate; ++size)
        sponge.absorb({ &zero, 1 });
}

void sha3(std::span<uint8_t> digest, std::span<const uint8_t> data)
{
    hash(digest, data, 200 - 2 * digest.size(), 24, 0x06);
}

void shake(unsigned securityBits, std::span<uint8_t> output, std::span<const uint8_t> data)
{
    hash(output, data, rateForSecurity(securityBits), 24, 0x1f);
}

void cshake(unsigned securityBits, std::span<uint8_t> output, std::span<const uint8_t> data, std::span<const uint8_t> functionName, std::span<const uint8_t> customization)
{
    if (functionName.empty() && customization.empty()) {
        shake(securityBits, output, data);
        return;
    }
    size_t rate = rateForSecurity(securityBits);
    Sponge sponge(rate);
    absorbPaddedStrings(sponge, rate, { functionName, customization });
    sponge.absorb(data);
    sponge.finish(0x04);
    sponge.squeeze(output);
}

void turboShake(unsigned securityBits, std::span<uint8_t> output, std::span<const uint8_t> data, uint8_t domainSeparation)
{
    hash(output, data, rateForSecurity(securityBits), 12, domainSeparation);
}

// Absorbs bytes begin to end (or the last byte) of the concatenation of parts.
static void absorbRange(Sponge& sponge, std::span<const std::span<const uint8_t>> parts, uint64_t begin, uint64_t end)
{
    for (auto part : parts) {
        uint64_t partSize = part.size();
        if (begin < partSize) {
            uint64_t stop = std::min(end, partSize);
            sponge.absorb(part.subspan(static_cast<size_t>(begin), static_cast<size_t>(stop - begin)));
        }
        if (end <= partSize)
            return;
        begin = begin > partSize ? begin - partSize : 0;
        end -= partSize;
    }
}

void kangarooTwelve(unsigned securityBits, std::span<uint8_t> output, std::span<const uint8_t> data, std::span<const uint8_t> customization)
{
    // The input S = M || C || length_encode(|C|) is cut into 8192-byte chunks:
    // the first goes to the final node, and each later one to a leaf whose
    // chaining value the final node absorbs.
    constexpr uint64_t chunkSize = 8192;
    uint8_t buffer[9];
    std::span<const uint8_t> parts[] = { data, customization, encodeInteger(buffer, customization.size(), false, 0) };
    uint64_t size = static_cast<uint64_t>(data.size()) + static_cast<uint64_t>(customization.size()) + parts[2].size();
    size_t rate = rateForSecurity(securityBits);
    Sponge finalNode(rate, 12);
    absorbRange(finalNode, parts, 0, chunkSize);
    if (size <= chunkSize) {
        finalNode.finish(0x07);
        finalNode.squeeze(output);
        return;
    }

    static constexpr uint8_t chainingStart[8] = { 0x03 };
    finalNode.absorb(chainingStart);
    // Chaining values are 32 bytes for KT128 and 64 for KT256.
    uint8_t chainingValueBuffer[64];
    auto chainingValue = std::span { chainingValueBuffer }.first(securityBits / 4);
    uint64_t leaves = 0;
    for (uint64_t begin = chunkSize; begin < size; begin += chunkSize, ++leaves) {
        Sponge leaf(rate, 12);
        absorbRange(leaf, parts, begin, begin + chunkSize);
        leaf.finish(0x0b);
        leaf.squeeze(chainingValue);
        finalNode.absorb(chainingValue);
    }
    static constexpr uint8_t chainingEnd[2] = { 0xff, 0xff };
    uint8_t leavesBuffer[9];
    finalNode.absorb(encodeInteger(leavesBuffer, leaves, false, 0));
    finalNode.absorb(chainingEnd);
    finalNode.finish(0x06);
    finalNode.squeeze(output);
}

void kmac(unsigned securityBits, std::span<uint8_t> output, std::span<const uint8_t> key, std::span<const uint8_t> data, std::span<const uint8_t> customization)
{
    // KMAC is cSHAKE, named "KMAC", of bytepad(encode_string(K), rate) || X ||
    // right_encode(L), with L in bits.
    static constexpr uint8_t functionName[] = { 'K', 'M', 'A', 'C' };
    size_t rate = rateForSecurity(securityBits);
    Sponge sponge(rate);
    absorbPaddedStrings(sponge, rate, { functionName, customization });
    absorbPaddedStrings(sponge, rate, { key });
    sponge.absorb(data);
    uint8_t buffer[9];
    sponge.absorb(encodeInteger(buffer, 8 * static_cast<uint64_t>(output.size()), false));
    sponge.finish(0x04);
    sponge.squeeze(output);
}

} // namespace WebCore::Keccak
