#pragma once

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>

// The Keccak family for Web Crypto's modern algorithms and Ed448: SHA-3 and
// SHAKE (FIPS 202), cSHAKE and KMAC (NIST SP 800-185), TurboSHAKE and
// KangarooTwelve (RFC 9861). Lengths are in bytes; securityBits is 128 or 256.
namespace WebCore::Keccak {

// An incremental sponge on Keccak-p[1600] with 24 rounds, or 12 for
// TurboSHAKE and KangarooTwelve.
class Sponge {
public:
    // The rate: 168 bytes for 128-bit security, 136 for 256; SHA-3's are
    // 200 - 2 * digest size.
    explicit Sponge(size_t rate, unsigned rounds = 24);
    // Wipes the state, which can hold keys (KMAC, Ed448).
    ~Sponge();
    void absorb(std::span<const uint8_t>);
    // Pads with the domain bits (0x06 for SHA-3, 0x1F for SHAKE, 0x04 for
    // cSHAKE, TurboSHAKE's own byte) and starts squeezing.
    void finish(uint8_t domain);
    void squeeze(std::span<uint8_t>);

private:
    uint64_t m_state[25];
    size_t m_rate;
    size_t m_offset { 0 };
    unsigned m_rounds;
};

// What to hash, one part after the other.
using Parts = std::initializer_list<std::span<const uint8_t>>;

// digest.size() is 28, 32, 48 or 64: SHA3-224, -256, -384 or -512.
void sha3(std::span<uint8_t> digest, Parts);
void shake(unsigned securityBits, std::span<uint8_t> output, Parts);
// SHAKE with its output still to squeeze.
Sponge shake(unsigned securityBits, Parts);
// With functionName and customization both empty, cSHAKE is SHAKE.
void cshake(unsigned securityBits, std::span<uint8_t> output, std::span<const uint8_t> data, std::span<const uint8_t> functionName, std::span<const uint8_t> customization);
// domainSeparation is 0x01 to 0x7F.
void turboShake(unsigned securityBits, std::span<uint8_t> output, std::span<const uint8_t> data, uint8_t domainSeparation);
// KT128 (securityBits 128) or KT256 (256).
void kangarooTwelve(unsigned securityBits, std::span<uint8_t> output, std::span<const uint8_t> data, std::span<const uint8_t> customization);
// KMAC128 or KMAC256 (not KMACXOF): the output length is part of the input.
void kmac(unsigned securityBits, std::span<uint8_t> output, std::span<const uint8_t> key, std::span<const uint8_t> data, std::span<const uint8_t> customization);

} // namespace WebCore::Keccak
