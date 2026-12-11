#include "config.h"
#include "AesOcbSOS2.h"

#include "CryptoUtilitiesSOS2.h"
#include <array>
#include <bit>
#include <cstring>
#include <mbedtls/aes.h>
#include <mbedtls/platform_util.h>
#include <wtf/CryptographicUtilities.h>

namespace WebCore::AESOCB {

using Block = std::array<uint8_t, 16>;

static void xorBlock(Block& block, const Block& other)
{
    for (size_t i = 0; i < 16; ++i)
        block[i] ^= other[i];
}

// RFC 7253's double(): times x in GF(2^128), modulo x^128 + x^7 + x^2 + x + 1,
// with no branch on the key-derived top bit.
static Block doubled(const Block& block)
{
    Block result;
    for (size_t i = 0; i < 15; ++i)
        result[i] = static_cast<uint8_t>((block[i] << 1) | (block[i + 1] >> 7));
    result[15] = static_cast<uint8_t>((block[15] << 1) ^ (0x87 & -(block[0] >> 7)));
    return result;
}

namespace {

// One message's work under one key: the AES key schedules, the L values, the
// running offset and checksum and a block in hand, all wiped when it goes.
class Context {
public:
    ~Context()
    {
        mbedtls_platform_zeroize(m_l.data(), m_lCount * sizeof(Block));
        for (Block* block : { &m_offset, &m_checksum, &m_block })
            mbedtls_platform_zeroize(block->data(), block->size());
    }

    // The key is 16, 24 or 32 bytes. Decryption needs both key schedules.
    bool setKey(std::span<const uint8_t> key, bool decrypt)
    {
        if (!CryptoSOS2::setAESKey(m_encryption, key, true) || (decrypt && !CryptoSOS2::setAESKey(m_decryption, key, false)))
            return false;
        // L_* = ENCIPHER(K, zeros(128)).
        m_l[lStar] = { };
        encipher(m_l[lStar]);
        m_lCount = 1;
        return true;
    }

    // Offset_0, from the nonce (1 to 15 bytes) and the tag length.
    void start(std::span<const uint8_t> nonce, size_t tagSize)
    {
        // Nonce = num2str(TAGLEN mod 128, 7) || zeros(120 - bitlen(N)) || 1 || N.
        m_block = { };
        m_block[0] = static_cast<uint8_t>((tagSize * 8 % 128) << 1);
        m_block[15 - nonce.size()] |= 1;
        memcpy(m_block.data() + 16 - nonce.size(), nonce.data(), nonce.size());
        // Ktop enciphers the nonce block without its last six bits, bottom.
        unsigned bottom = m_block[15] & 0x3f;
        m_block[15] &= 0xc0;
        encipher(m_block);
        // Stretch = Ktop || (Ktop[1..64] xor Ktop[9..72]), and
        // Offset_0 = Stretch[1 + bottom..128 + bottom].
        auto stretch = [&](size_t index) -> unsigned {
            return index < 16 ? m_block[index] : m_block[index - 16] ^ m_block[index - 15];
        };
        unsigned byteShift = bottom / 8;
        unsigned bitShift = bottom % 8;
        for (size_t i = 0; i < 16; ++i)
            m_offset[i] = static_cast<uint8_t>((stretch(i + byteShift) << bitShift) | (stretch(i + byteShift + 1) >> (8 - bitShift)));
        m_checksum = { };
    }

    // Encrypts or decrypts the text once started, adding its plain text to
    // the checksum.
    void crypt(std::span<uint8_t> output, std::span<const uint8_t> input, bool encrypt)
    {
        size_t blocks = input.size() / 16;
        for (size_t i = 0; i < blocks; ++i) {
            nextOffset(i);
            memcpy(m_block.data(), input.data() + 16 * i, 16);
            if (encrypt)
                xorBlock(m_checksum, m_block);
            xorBlock(m_block, m_offset);
            mbedtls_aes_crypt_ecb(encrypt ? &m_encryption.value : &m_decryption.value, encrypt ? MBEDTLS_AES_ENCRYPT : MBEDTLS_AES_DECRYPT, m_block.data(), m_block.data());
            xorBlock(m_block, m_offset);
            if (!encrypt)
                xorBlock(m_checksum, m_block);
            memcpy(output.data() + 16 * i, m_block.data(), 16);
        }
        size_t rest = input.size() % 16;
        if (!rest)
            return;
        // A last partial block takes the first bytes of Pad = ENCIPHER(K, Offset_*),
        // where Offset_* = Offset_m xor L_*, and the checksum P_* || 1 || zeros.
        xorBlock(m_offset, m_l[lStar]);
        m_block = m_offset;
        encipher(m_block);
        for (size_t j = 0; j < rest; ++j) {
            uint8_t in = input[16 * blocks + j];
            uint8_t out = static_cast<uint8_t>(in ^ m_block[j]);
            output[16 * blocks + j] = out;
            m_checksum[j] ^= encrypt ? in : out;
        }
        m_checksum[rest] ^= 0x80;
    }

    // The whole 16-byte tag, once the text is done:
    // ENCIPHER(K, Checksum_* xor Offset_* xor L_$) xor HASH(K, A).
    const Block& tag(std::span<const uint8_t> associatedData)
    {
        xorBlock(m_checksum, m_offset);
        xorBlock(m_checksum, l(lDollar));
        encipher(m_checksum);
        // HASH sums the associated data's blocks, offset as the text's are
        // but from zero and enciphered, into the tag.
        m_offset = { };
        size_t blocks = associatedData.size() / 16;
        for (size_t i = 0; i < blocks; ++i) {
            nextOffset(i);
            memcpy(m_block.data(), associatedData.data() + 16 * i, 16);
            hashBlock();
        }
        if (size_t rest = associatedData.size() % 16) {
            xorBlock(m_offset, m_l[lStar]);
            m_block = { };
            memcpy(m_block.data(), associatedData.data() + 16 * blocks, rest);
            m_block[rest] = 0x80;
            hashBlock();
        }
        return m_checksum;
    }

private:
    // L_* is the enciphered zero block, and each L value after doubles the one
    // before: L_$, then L_0, L_1 and so on. Block i, counting from 1, offsets
    // with L_ntz(i), and there are fewer than 2^(bits of size_t - 4) blocks.
    static constexpr size_t lStar = 0;
    static constexpr size_t lDollar = 1;
    static constexpr size_t lZero = 2;

    void encipher(Block& block)
    {
        mbedtls_aes_crypt_ecb(&m_encryption.value, MBEDTLS_AES_ENCRYPT, block.data(), block.data());
    }

    // Fills the L values up to index as the block count reaches them.
    const Block& l(size_t index)
    {
        for (; m_lCount <= index; ++m_lCount)
            m_l[m_lCount] = doubled(m_l[m_lCount - 1]);
        return m_l[index];
    }

    // Offset_i = Offset_{i-1} xor L_ntz(i), for the block at index (i - 1).
    void nextOffset(size_t index)
    {
        xorBlock(m_offset, l(lZero + std::countr_zero(index + 1)));
    }

    void hashBlock()
    {
        xorBlock(m_block, m_offset);
        encipher(m_block);
        xorBlock(m_checksum, m_block);
    }

    CryptoSOS2::AESContext m_encryption;
    CryptoSOS2::AESContext m_decryption;
    std::array<Block, lZero + sizeof(size_t) * 8 - 4> m_l;
    size_t m_lCount { 0 };
    Block m_offset;
    Block m_checksum;
    Block m_block;
};

} // namespace

static bool validSizes(std::span<const uint8_t> key, std::span<const uint8_t> nonce, size_t tagSize)
{
    return (key.size() == 16 || key.size() == 24 || key.size() == 32)
        && nonce.size() >= 1 && nonce.size() <= 15
        && tagSize >= 1 && tagSize <= 16;
}

bool encrypt(std::span<uint8_t> output, std::span<const uint8_t> key, std::span<const uint8_t> nonce, std::span<const uint8_t> associatedData, std::span<const uint8_t> plainText, size_t tagSize)
{
    Context context;
    if (!validSizes(key, nonce, tagSize) || output.size() < tagSize || output.size() - tagSize != plainText.size() || !context.setKey(key, false))
        return false;
    context.start(nonce, tagSize);
    context.crypt(output.first(plainText.size()), plainText, true);
    memcpy(output.data() + plainText.size(), context.tag(associatedData).data(), tagSize);
    return true;
}

bool decrypt(std::span<uint8_t> output, std::span<const uint8_t> key, std::span<const uint8_t> nonce, std::span<const uint8_t> associatedData, std::span<const uint8_t> cipherText, size_t tagSize)
{
    Context context;
    bool valid = validSizes(key, nonce, tagSize) && cipherText.size() >= tagSize && output.size() == cipherText.size() - tagSize && context.setKey(key, true);
    if (valid) {
        context.start(nonce, tagSize);
        context.crypt(output, cipherText.first(output.size()), false);
        valid = !constantTimeMemcmp(std::span { context.tag(associatedData) }.first(tagSize), cipherText.subspan(output.size()));
    }
    if (!valid)
        mbedtls_platform_zeroize(output.data(), output.size());
    return valid;
}

} // namespace WebCore::AESOCB
