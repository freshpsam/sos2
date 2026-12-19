#include "config.h"
#include "CryptoUtilitiesSOS2.h"

#include <cstring>
#include <mbedtls/aes.h>
#include <mbedtls/platform_util.h>
#include <wtf/CryptographicUtilities.h>
#include <wtf/CryptographicallyRandomNumber.h>

namespace WebCore::CryptoSOS2 {

using DigestContext = Scoped<mbedtls_md_context_t, mbedtls_md_init, mbedtls_md_free>;

int randomBytes(void*, unsigned char* output, size_t length)
{
    cryptographicallyRandomValues(std::span { output, length });
    return 0;
}

ExceptionOr<Vector<uint8_t>> operationResult(std::optional<Vector<uint8_t>>&& result)
{
    if (!result)
        return Exception { ExceptionCode::OperationError };
    return WTF::move(*result);
}

const mbedtls_md_info_t* digestInfo(CryptoAlgorithmIdentifier identifier)
{
    switch (identifier) {
    case CryptoAlgorithmIdentifier::SHA_1:
        return mbedtls_md_info_from_type(MBEDTLS_MD_SHA1);
    case CryptoAlgorithmIdentifier::SHA_256:
        return mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    case CryptoAlgorithmIdentifier::SHA_384:
        return mbedtls_md_info_from_type(MBEDTLS_MD_SHA384);
    case CryptoAlgorithmIdentifier::SHA_512:
        return mbedtls_md_info_from_type(MBEDTLS_MD_SHA512);
    default:
        return nullptr;
    }
}

std::optional<Vector<uint8_t>> digest(const mbedtls_md_info_t* info, std::span<const uint8_t> data)
{
    if (!info)
        return std::nullopt;
    Vector<uint8_t> result(mbedtls_md_get_size(info));
    if (mbedtls_md(info, data.data(), data.size(), result.mutableSpan().data()))
        return std::nullopt;
    return result;
}

Vector<uint8_t> bytes(const mbedtls_mpi& value, size_t length)
{
    Vector<uint8_t> result(length ? length : mbedtls_mpi_size(&value));
    if (mbedtls_mpi_write_binary(&value, result.mutableSpan().data(), result.size()))
        return { };
    return result;
}

std::span<const uint8_t> withoutLeadingZeros(std::span<const uint8_t> value)
{
    while (!value.empty() && !value.front())
        value = value.subspan(1);
    return value;
}

std::optional<std::span<const uint8_t>> DERReader::read(uint8_t tag)
{
    if (m_data.size() < 2 || m_data[0] != tag)
        return std::nullopt;
    size_t length = m_data[1];
    size_t offset = 2;
    // Up to three length bytes: keys stay far below 16 MiB. Enforce canonical DER.
    if (length & 0x80) {
        size_t count = length & 0x7f;
        if (!count || count > 3 || m_data.size() < offset + count || !m_data[offset])
            return std::nullopt;
        length = 0;
        for (size_t i = 0; i < count; ++i)
            length = length << 8 | m_data[offset + i];
        if (length < 0x80)
            return std::nullopt;
        offset += count;
    }
    if (m_data.size() - offset < length)
        return std::nullopt;
    auto contents = m_data.subspan(offset, length);
    m_data = m_data.subspan(offset + length);
    return contents;
}

std::optional<std::span<const uint8_t>> DERReader::readUnsigned()
{
    auto contents = read(0x02);
    if (!contents || contents->empty() || contents->front() & 0x80)
        return std::nullopt;
    if (contents->size() > 1 && !(*contents)[0] && !((*contents)[1] & 0x80))
        return std::nullopt;
    return withoutLeadingZeros(*contents);
}

void appendDER(Vector<uint8_t>& output, uint8_t tag, std::span<const uint8_t> contents)
{
    output.append(tag);
    size_t length = contents.size();
    if (length < 0x80)
        output.append(static_cast<uint8_t>(length));
    else {
        int count = length > 0xffff ? 3 : length > 0xff ? 2 : 1;
        output.append(static_cast<uint8_t>(0x80 | count));
        for (int i = count - 1; i >= 0; --i)
            output.append(static_cast<uint8_t>(length >> (8 * i)));
    }
    output.append(contents);
}

void appendDERInteger(Vector<uint8_t>& output, std::span<const uint8_t> unsignedValue)
{
    auto value = withoutLeadingZeros(unsignedValue);
    Vector<uint8_t> contents;
    // A leading zero byte keeps the number positive, and is all there is of zero.
    if (value.empty() || value.front() & 0x80)
        contents.append(0);
    contents.append(value);
    appendDER(output, 0x02, contents.span());
}

// The contents of the one element data holds, when it has this tag.
static std::optional<std::span<const uint8_t>> readOnly(std::span<const uint8_t> data, uint8_t tag)
{
    DERReader reader(data);
    auto contents = reader.read(tag);
    if (!reader.atEnd())
        return std::nullopt;
    return contents;
}

static bool readAlgorithm(DERReader& reader, KeyInfo& info)
{
    auto algorithm = reader.read(0x30);
    if (!algorithm)
        return false;
    DERReader algorithmReader(*algorithm);
    auto identifier = algorithmReader.read(0x06);
    if (!identifier)
        return false;
    info.algorithm = *identifier;
    info.parameters = algorithmReader.remaining();
    return true;
}

std::optional<KeyInfo> parseSubjectPublicKeyInfo(std::span<const uint8_t> data)
{
    auto sequence = readOnly(data, 0x30);
    if (!sequence)
        return std::nullopt;
    DERReader reader(*sequence);
    KeyInfo info;
    if (!readAlgorithm(reader, info))
        return std::nullopt;
    // A BIT STRING of whole bytes.
    auto key = reader.read(0x03);
    if (!key || key->empty() || key->front() || !reader.atEnd())
        return std::nullopt;
    info.key = key->subspan(1);
    return info;
}

std::optional<KeyInfo> parsePrivateKeyInfo(std::span<const uint8_t> data)
{
    auto sequence = readOnly(data, 0x30);
    if (!sequence)
        return std::nullopt;
    DERReader reader(*sequence);
    KeyInfo info;
    // Version 0 only, as GCrypt and OpenSSL take it, with optional attributes [0].
    auto version = reader.read(0x02);
    if (!version || version->size() != 1 || version->front() || !readAlgorithm(reader, info))
        return std::nullopt;
    auto key = reader.read(0x04);
    if (!key || (!reader.atEnd() && !reader.read(0xa0)) || !reader.atEnd())
        return std::nullopt;
    info.key = *key;
    return info;
}

Vector<uint8_t> encodeSubjectPublicKeyInfo(std::span<const uint8_t> algorithmIdentifier, std::span<const uint8_t> key)
{
    Vector<uint8_t> bits;
    bits.append(0);
    bits.append(key);
    Vector<uint8_t> contents(algorithmIdentifier);
    appendDER(contents, 0x03, bits.span());
    Vector<uint8_t> result;
    appendDER(result, 0x30, contents.span());
    return result;
}

Vector<uint8_t> encodePrivateKeyInfo(std::span<const uint8_t> algorithmIdentifier, std::span<const uint8_t> key)
{
    static constexpr uint8_t version[] = { 0x02, 0x01, 0x00 };
    Vector<uint8_t> contents(std::span { version });
    contents.append(algorithmIdentifier);
    appendDER(contents, 0x04, key);
    Vector<uint8_t> result;
    appendDER(result, 0x30, contents.span());
    return result;
}

void prepareAES()
{
    // A static's first run is locked, and what it wrote is seen by every thread after.
    static bool prepared = [] {
        AESContext context;
        uint8_t key[16] { };
        return !mbedtls_aes_setkey_enc(&context.value, key, 128);
    }();
    UNUSED_VARIABLE(prepared);
}

bool setAESKey(AESContext& context, std::span<const uint8_t> key, bool encrypt)
{
    prepareAES();
    unsigned bits = key.size() * 8;
    return !(encrypt ? mbedtls_aes_setkey_enc(&context.value, key.data(), bits) : mbedtls_aes_setkey_dec(&context.value, key.data(), bits));
}

std::optional<Vector<uint8_t>> aesCBC(std::span<const uint8_t> key, std::span<const uint8_t> iv, std::span<const uint8_t> input, bool encrypt, bool padding)
{
    AESContext context;
    if (iv.size() != 16 || !setAESKey(context, key, encrypt))
        return std::nullopt;
    Vector<uint8_t> data(input);
    if (encrypt && padding) {
        uint8_t count = 16 - input.size() % 16;
        data.insertFill(data.size(), count, count);
    }
    if (data.size() % 16 || (padding && data.isEmpty()))
        return std::nullopt;
    uint8_t chain[16];
    uint8_t saved[16];
    memcpy(chain, iv.data(), 16);
    for (size_t offset = 0; offset < data.size(); offset += 16) {
        uint8_t* block = data.mutableSpan().subspan(offset, 16).data();
        if (encrypt) {
            for (int i = 0; i < 16; ++i)
                block[i] ^= chain[i];
            mbedtls_aes_crypt_ecb(&context.value, MBEDTLS_AES_ENCRYPT, block, block);
            memcpy(chain, block, 16);
        } else {
            memcpy(saved, block, 16);
            mbedtls_aes_crypt_ecb(&context.value, MBEDTLS_AES_DECRYPT, block, block);
            for (int i = 0; i < 16; ++i)
                block[i] ^= chain[i];
            memcpy(chain, saved, 16);
        }
    }
    mbedtls_platform_zeroize(chain, sizeof(chain));
    mbedtls_platform_zeroize(saved, sizeof(saved));
    if (encrypt || !padding)
        return data;
    uint8_t count = data.last();
    uint8_t bad = static_cast<uint8_t>((!count) | (count > 16));
    size_t blockStart = data.size() - 16;
    for (size_t i = 0; i < 16; ++i) {
        uint8_t inPad = static_cast<uint8_t>(static_cast<int32_t>(static_cast<uint32_t>(16 - i) - static_cast<uint32_t>(count) - 1) >> 31);
        bad |= (data[blockStart + i] ^ count) & inPad;
    }
    if (bad) {
        mbedtls_platform_zeroize(data.mutableSpan().data(), data.size());
        return std::nullopt;
    }
    data.shrink(data.size() - count);
    return data;
}

std::optional<Vector<uint8_t>> aesCTR(std::span<const uint8_t> key, std::span<const uint8_t> counterBlock, size_t counterBits, std::span<const uint8_t> input)
{
    AESContext context;
    if (counterBlock.size() != 16 || !counterBits || counterBits > 128 || !setAESKey(context, key, true))
        return std::nullopt;
    // Like GCrypt, refuse more blocks than the counter can count without repeating.
    size_t blocks = (input.size() + 15) / 16;
    if (counterBits < sizeof(size_t) * 8 && blocks > static_cast<size_t>(1) << counterBits)
        return std::nullopt;
    uint8_t counter[16];
    uint8_t stream[16];
    memcpy(counter, counterBlock.data(), 16);
    Vector<uint8_t> output(input);
    for (size_t offset = 0; offset < output.size(); offset += 16) {
        mbedtls_aes_crypt_ecb(&context.value, MBEDTLS_AES_ENCRYPT, counter, stream);
        for (size_t i = 0; i < 16 && offset + i < output.size(); ++i)
            output[offset + i] ^= stream[i];
        // Add one to the low counterBits only, wrapping around inside them.
        size_t bits = counterBits;
        for (int i = 15; bits; --i) {
            uint8_t mask = bits >= 8 ? 0xff : (1 << bits) - 1;
            uint8_t low = (counter[i] + 1) & mask;
            counter[i] = (counter[i] & ~mask) | low;
            if (low)
                break;
            bits = bits > 8 ? bits - 8 : 0;
        }
    }
    mbedtls_platform_zeroize(counter, sizeof(counter));
    mbedtls_platform_zeroize(stream, sizeof(stream));
    return output;
}

std::optional<Vector<uint8_t>> aesKeyWrap(std::span<const uint8_t> key, std::span<const uint8_t> input, bool wrap)
{
    static constexpr uint8_t initialValue[8] = { 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6 };
    // The data in 64-bit blocks after the integrity block A, at least two of them.
    AESContext context;
    if (input.size() % 8 || input.size() < (wrap ? 16u : 24u) || !setAESKey(context, key, wrap))
        return std::nullopt;
    size_t blocks = input.size() / 8 - !wrap;
    Vector<uint8_t> buffer;
    if (wrap)
        buffer.append(std::span { initialValue });
    buffer.append(input);
    uint8_t* a = buffer.mutableSpan().data();
    uint8_t block[16];
    for (int step = 0; step < 6; ++step) {
        for (size_t k = 1; k <= blocks; ++k) {
            size_t i = wrap ? k : blocks + 1 - k;
            uint64_t t = blocks * (wrap ? step : 5 - step) + i;
            uint8_t* r = a + 8 * i;
            memcpy(block, a, 8);
            memcpy(block + 8, r, 8);
            // A carries t added in after encrypting, or taken out before decrypting.
            for (int b = 7; !wrap && b >= 0; --b)
                block[b] ^= static_cast<uint8_t>(t >> (8 * (7 - b)));
            mbedtls_aes_crypt_ecb(&context.value, wrap ? MBEDTLS_AES_ENCRYPT : MBEDTLS_AES_DECRYPT, block, block);
            for (int b = 7; wrap && b >= 0; --b)
                block[b] ^= static_cast<uint8_t>(t >> (8 * (7 - b)));
            memcpy(a, block, 8);
            memcpy(r, block + 8, 8);
        }
    }
    mbedtls_platform_zeroize(block, sizeof(block));
    if (wrap)
        return buffer;
    if (constantTimeMemcmp(std::span<const uint8_t> { a, 8 }, std::span<const uint8_t> { initialValue })) {
        mbedtls_platform_zeroize(buffer.mutableSpan().data(), buffer.size());
        return std::nullopt;
    }
    Vector<uint8_t> result(buffer.span().subspan(8));
    mbedtls_platform_zeroize(buffer.mutableSpan().data(), buffer.size());
    return result;
}

std::optional<Vector<uint8_t>> pbkdf2(const mbedtls_md_info_t* info, std::span<const uint8_t> password, std::span<const uint8_t> salt, size_t iterations, size_t length)
{
    DigestContext context;
    if (!info || !iterations || mbedtls_md_setup(&context.value, info, 1) || mbedtls_md_hmac_starts(&context.value, password.data(), password.size()))
        return std::nullopt;
    size_t hashSize = mbedtls_md_get_size(info);
    if (!hashSize || static_cast<uint64_t>(length) > static_cast<uint64_t>(UINT32_MAX) * hashSize)
        return std::nullopt;
    Vector<uint8_t> result(length);
    uint8_t u[MBEDTLS_MD_MAX_SIZE];
    uint8_t t[MBEDTLS_MD_MAX_SIZE];
    bool ok = true;
    uint32_t index = 1;
    for (size_t offset = 0; offset < length; ++index, offset += hashSize) {
        uint8_t counter[4] = { static_cast<uint8_t>(index >> 24), static_cast<uint8_t>(index >> 16), static_cast<uint8_t>(index >> 8), static_cast<uint8_t>(index) };
        if (mbedtls_md_hmac_reset(&context.value) || mbedtls_md_hmac_update(&context.value, salt.data(), salt.size())
            || mbedtls_md_hmac_update(&context.value, counter, 4) || mbedtls_md_hmac_finish(&context.value, u)) {
            ok = false;
            break;
        }
        memcpy(t, u, hashSize);
        for (size_t round = 1; round < iterations; ++round) {
            if (mbedtls_md_hmac_reset(&context.value) || mbedtls_md_hmac_update(&context.value, u, hashSize) || mbedtls_md_hmac_finish(&context.value, u)) {
                ok = false;
                break;
            }
            for (size_t i = 0; i < hashSize; ++i)
                t[i] ^= u[i];
        }
        if (!ok)
            break;
        memcpy(result.mutableSpan().subspan(offset).data(), t, std::min<size_t>(hashSize, length - offset));
    }
    mbedtls_platform_zeroize(u, sizeof(u));
    mbedtls_platform_zeroize(t, sizeof(t));
    if (!ok) {
        mbedtls_platform_zeroize(result.mutableSpan().data(), result.size());
        return std::nullopt;
    }
    return result;
}

} // namespace WebCore::CryptoSOS2
