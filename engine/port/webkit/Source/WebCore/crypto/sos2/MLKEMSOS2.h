#pragma once

#include "CryptoAlgorithmIdentifier.h"
#include <cstddef>
#include <cstdint>
#include <span>

// ML-KEM-512, -768 and -1024 (FIPS 203), the module-lattice KEM of Web
// Crypto's modern algorithms, on KeccakSOS2's SHA-3 and SHAKE. A private key
// is the 64-byte seed d || z of ML-KEM.KeyGen_internal; each decapsulation
// expands it again. Public keys are 800, 1184 or 1568 bytes, ciphertexts 768,
// 1088 or 1568, shared secrets 32. The identifier is one of ML-KEM's.
namespace WebCore::MLKEM {

constexpr size_t seedSize = 64, sharedSecretSize = 32, randomnessSize = 32;

size_t publicKeySize(CryptoAlgorithmIdentifier);
size_t ciphertextSize(CryptoAlgorithmIdentifier);

// publicKey.size() is publicKeySize(); with any other size nothing is written.
void publicKeyFromSeed(CryptoAlgorithmIdentifier, std::span<uint8_t> publicKey, std::span<const uint8_t, seedSize> seed);
// ML-KEM.Encaps_internal, with randomness as its m. False, with nothing
// written, for a public key that fails FIPS 203's check or a ciphertext buffer
// of the wrong size.
bool encapsulate(CryptoAlgorithmIdentifier, std::span<uint8_t> ciphertext, std::span<uint8_t, sharedSecretSize> sharedSecret, std::span<const uint8_t> publicKey, std::span<const uint8_t, randomnessSize> randomness);
// ML-KEM.Decaps_internal, with implicit rejection: a ciphertext that does not
// encrypt again to itself gives J(z || c), chosen in constant time. False only
// for a ciphertext of the wrong size.
bool decapsulate(CryptoAlgorithmIdentifier, std::span<uint8_t, sharedSecretSize> sharedSecret, std::span<const uint8_t, seedSize> seed, std::span<const uint8_t> ciphertext);

} // namespace WebCore::MLKEM
