#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

// ML-DSA-44, -65 and -87 (FIPS 204), pure ML-DSA with a context string, for
// Web Crypto's modern algorithms, on KeccakSOS2's SHAKE. A private key is the
// 32-byte seed xi of ML-DSA.KeyGen_internal; each signature expands it again.
// Public keys are 1312, 1952 or 2592 bytes, signatures 2420, 3309 or 4627. A
// context is at most 255 bytes: callers refuse longer ones.
namespace WebCore::MLDSA {

enum class Parameters : uint8_t { MLDSA44, MLDSA65, MLDSA87 };
constexpr size_t seedSize = 32, randomnessSize = 32;

size_t publicKeySize(Parameters);
size_t signatureSize(Parameters);

// publicKey.size() is publicKeySize(); with any other size nothing is written.
void publicKeyFromSeed(Parameters, std::span<uint8_t> publicKey, std::span<const uint8_t, seedSize> seed);
// ML-DSA.Sign (FIPS 204 5.2) with randomness as its rnd: fresh random bytes
// for the default hedged variant, all zeros for the deterministic one.
// signature.size() is signatureSize(); with any other size, or a longer
// context, nothing is written.
void sign(Parameters, std::span<uint8_t> signature, std::span<const uint8_t, seedSize> seed, std::span<const uint8_t> message, std::span<const uint8_t> context, std::span<const uint8_t, randomnessSize> randomness);
// ML-DSA.Verify (5.3); false for a signature or public key of the wrong size
// or a context over 255 bytes too.
bool verify(Parameters, std::span<const uint8_t> signature, std::span<const uint8_t> publicKey, std::span<const uint8_t> message, std::span<const uint8_t> context);

} // namespace WebCore::MLDSA
