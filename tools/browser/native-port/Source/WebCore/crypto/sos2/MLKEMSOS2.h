#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

// ML-KEM-512, -768 and -1024 (FIPS 203), the module-lattice KEM of Web
// Crypto's modern algorithms, on KeccakSOS2's SHA-3 and SHAKE. A private key
// is the 64-byte seed d || z of ML-KEM.KeyGen_internal; each decapsulation
// expands it again. Public keys are 800, 1184 or 1568 bytes, ciphertexts 768,
// 1088 or 1568, shared secrets 32.
namespace WebCore::MLKEM {

enum class Parameters : uint8_t { MLKEM512, MLKEM768, MLKEM1024 };
constexpr size_t seedSize = 64, sharedSecretSize = 32, randomnessSize = 32;

size_t publicKeySize(Parameters);
size_t ciphertextSize(Parameters);

// publicKey.size() is publicKeySize(); with any other size nothing is written.
void publicKeyFromSeed(Parameters, std::span<uint8_t> publicKey, std::span<const uint8_t, seedSize> seed);
// The encapsulation key check of FIPS 203 7.2: the size, and every 12-bit
// coefficient below q.
bool publicKeyValid(Parameters, std::span<const uint8_t> publicKey);
// ML-KEM.Encaps_internal, with randomness as its m. False, with nothing
// written, for a public key that fails publicKeyValid() or a ciphertext buffer
// of the wrong size.
bool encapsulate(Parameters, std::span<uint8_t> ciphertext, std::span<uint8_t, sharedSecretSize> sharedSecret, std::span<const uint8_t> publicKey, std::span<const uint8_t, randomnessSize> randomness);
// ML-KEM.Decaps_internal, with implicit rejection: a ciphertext that does not
// encrypt again to itself gives J(z || c), chosen in constant time. False only
// for a ciphertext of the wrong size.
bool decapsulate(Parameters, std::span<uint8_t, sharedSecretSize> sharedSecret, std::span<const uint8_t, seedSize> seed, std::span<const uint8_t> ciphertext);

} // namespace WebCore::MLKEM
