#pragma once

#include <cstdint>
#include <span>

// Ed25519 (RFC 8032) and X25519 (RFC 7748) on one small field implementation,
// after TweetNaCl. Private keys are the 32-byte seeds and scalars Web Crypto uses.
namespace WebCore::Curve25519 {

void x25519(std::span<uint8_t, 32> result, std::span<const uint8_t, 32> scalar, std::span<const uint8_t, 32> u);
void x25519PublicKey(std::span<uint8_t, 32> result, std::span<const uint8_t, 32> scalar);

void ed25519PublicKey(std::span<uint8_t, 32> result, std::span<const uint8_t, 32> seed);
void ed25519Sign(std::span<uint8_t, 64> signature, std::span<const uint8_t, 32> seed, std::span<const uint8_t> message);
bool ed25519Verify(std::span<const uint8_t, 64> signature, std::span<const uint8_t, 32> publicKey, std::span<const uint8_t> message);

} // namespace WebCore::Curve25519
