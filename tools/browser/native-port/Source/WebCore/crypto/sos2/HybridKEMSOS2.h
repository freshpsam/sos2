#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

// The hybrid KEMs MLKEM768-P256, MLKEM768-X25519 (X-Wing) and MLKEM1024-P384
// of draft-irtf-cfrg-concrete-hybrid-kems-03 (and -04), CG framework: ML-KEM
// with a nominal group, SHAKE256 expanding the 32-byte seed that is the
// private key, and SHA3-256 combining ss_PQ || ss_T || ct_T || ek_T || label.
// Public keys and ciphertexts are ML-KEM's followed by the group's element:
// public keys 1249, 1216 or 1665 bytes, ciphertexts 1153, 1120 or 1665 (P-256
// and P-384 points uncompressed). Encapsulation takes the draft's EncapsDerand
// randomness: ML-KEM's 32 bytes, then the group's seed for RandomScalar (128,
// 32 or 48 bytes), 160, 64 or 80 in all. P-256 and P-384 run on Mbed TLS.
namespace WebCore::HybridKEM {

enum class Kind : uint8_t { MLKEM768_P256, MLKEM768_X25519, MLKEM1024_P384 };
constexpr size_t seedSize = 32, sharedSecretSize = 32;

size_t publicKeySize(Kind);
size_t ciphertextSize(Kind);
size_t randomnessSize(Kind);

// publicKey.size() is publicKeySize(); with any other size nothing is
// written. DeriveKeyPair's rejection sampling of the P-256 or P-384 scalar
// fails for a negligible share of seeds (below 2^-128): the key is all zeros
// then, which publicKeyValid() refuses.
void publicKeyFromSeed(Kind, std::span<uint8_t> publicKey, std::span<const uint8_t, seedSize> seed);
// The size, ML-KEM's encapsulation key check and, for P-256 and P-384, a point
// on the curve other than the point at infinity.
bool publicKeyValid(Kind, std::span<const uint8_t> publicKey);
// EncapsDerand (the -04 drafts' appendix A). False, with nothing written, for
// a public key that fails publicKeyValid(), wrong sizes, or randomness that
// gives no scalar (negligible for random bytes).
bool encapsulate(Kind, std::span<uint8_t> ciphertext, std::span<uint8_t, sharedSecretSize> sharedSecret, std::span<const uint8_t> publicKey, std::span<const uint8_t> randomness);
// Decaps. False for a ciphertext of the wrong size, a P-256 or P-384 element
// that is not a valid point (the draft's explicit rejection), or a seed that
// gives no scalar.
bool decapsulate(Kind, std::span<uint8_t, sharedSecretSize> sharedSecret, std::span<const uint8_t, seedSize> seed, std::span<const uint8_t> ciphertext);

} // namespace WebCore::HybridKEM
