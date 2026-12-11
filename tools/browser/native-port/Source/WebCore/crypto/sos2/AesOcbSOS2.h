#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

// AES-OCB (RFC 7253) for Web Crypto's AES-OCB, on Mbed TLS's AES: a key of 16,
// 24 or 32 bytes (AES-128, -192 or -256), a nonce of 1 to 15 bytes and a tag
// of 1 to 16 bytes (Web Crypto's are 8, 12 and 16). The output may start where
// the input does, for work in place, but must not overlap it otherwise.
namespace WebCore::AESOCB {

// output.size() is plainText.size() + tagSize: the cipher text, then the tag.
// False for bad sizes, with the output left alone.
bool encrypt(std::span<uint8_t> output, std::span<const uint8_t> key, std::span<const uint8_t> nonce, std::span<const uint8_t> associatedData, std::span<const uint8_t> plainText, size_t tagSize);
// cipherText ends with the tag and output.size() is cipherText.size() - tagSize.
// False for bad sizes or a tag that does not match (compared in constant
// time), with the output zeroed.
bool decrypt(std::span<uint8_t> output, std::span<const uint8_t> key, std::span<const uint8_t> nonce, std::span<const uint8_t> associatedData, std::span<const uint8_t> cipherText, size_t tagSize);

} // namespace WebCore::AESOCB
