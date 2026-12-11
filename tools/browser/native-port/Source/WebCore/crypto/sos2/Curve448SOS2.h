#pragma once

#include <cstdint>
#include <span>

// X448 (RFC 7748) and pure Ed448 (RFC 8032, not Ed448ph) on one small field
// implementation. Private keys are the 56-byte scalars and 57-byte seeds Web
// Crypto uses. An Ed448 context is at most 255 bytes: callers refuse longer ones.
namespace WebCore::Curve448 {

void x448(std::span<uint8_t, 56> result, std::span<const uint8_t, 56> scalar, std::span<const uint8_t, 56> u);
void x448PublicKey(std::span<uint8_t, 56> result, std::span<const uint8_t, 56> scalar);

void ed448PublicKey(std::span<uint8_t, 57> result, std::span<const uint8_t, 57> seed);
void ed448Sign(std::span<uint8_t, 114> signature, std::span<const uint8_t, 57> seed, std::span<const uint8_t> message, std::span<const uint8_t> context);
bool ed448Verify(std::span<const uint8_t, 114> signature, std::span<const uint8_t, 57> publicKey, std::span<const uint8_t> message, std::span<const uint8_t> context);

} // namespace WebCore::Curve448
