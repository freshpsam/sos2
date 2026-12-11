#pragma once

#include <cstdint>
#include <span>

// Argon2 (RFC 9106), the memory-hard password hash Web Crypto's modern
// algorithms derive bits with, on a BLAKE2b of its own. The lanes are filled
// one after another on the calling thread.
namespace WebCore::Argon2 {

enum class Variant : uint8_t { Argon2d = 0, Argon2i = 1, Argon2id = 2 };

// Fills tag with the Argon2 tag (version 0x13, RFC 9106's) of tag.size()
// bytes. The length is hashed in: a shorter tag is not a prefix of a longer
// one. The tag takes 4 to 2^32 - 1 bytes and each input at most 2^32 - 1;
// parallelism is 1 to 2^24 - 1, memoryKiB at least 8 * parallelism and passes
// at least 1. False when a parameter is invalid or the memory, about memoryKiB
// KiB, cannot be allocated.
bool derive(std::span<uint8_t> tag, Variant, std::span<const uint8_t> password, std::span<const uint8_t> salt, std::span<const uint8_t> secret, std::span<const uint8_t> associatedData, uint32_t parallelism, uint32_t memoryKiB, uint32_t passes);

} // namespace WebCore::Argon2
