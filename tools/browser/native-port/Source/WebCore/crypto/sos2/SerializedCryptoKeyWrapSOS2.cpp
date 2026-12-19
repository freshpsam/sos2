#include "config.h"
#include "SerializedCryptoKeyWrap.h"

#include "CryptoUtilitiesSOS2.h"
#include "WrappedCryptoKey.h"
#include <array>
#include <cstring>
#include <mbedtls/gcm.h>
#include <mbedtls/platform_util.h>
#include <mutex>
#include <wtf/CryptographicallyRandomNumber.h>
#include <wtf/NeverDestroyed.h>

namespace WebCore {

namespace {

constexpr size_t masterKeySize = 16;
constexpr size_t kekSize = 16;
constexpr size_t wrappedKEKSize = 24;
constexpr size_t tagSize = 16;
constexpr uint8_t zeroIV[12] { };

using GCMContext = CryptoSOS2::Scoped<mbedtls_gcm_context, mbedtls_gcm_init, mbedtls_gcm_free>;

const Vector<uint8_t>& sessionMasterKey()
{
    static LazyNeverDestroyed<Vector<uint8_t>> key;
    static std::once_flag once;
    std::call_once(once, [] {
        Vector<uint8_t> generated(masterKeySize);
        cryptographicallyRandomValues(generated.mutableSpan());
        key.construct(WTF::move(generated));
    });
    return key.get();
}

} // namespace

// Per-process random master key: wraps serialized keys in IndexedDB and
// structured clones with a fresh AES-128-GCM key encrypted under AES-KW.
std::optional<Vector<uint8_t>> defaultWebCryptoMasterKey()
{
    return sessionMasterKey();
}

bool wrapSerializedCryptoKey(const Vector<uint8_t>& masterKey, const Vector<uint8_t>& key, Vector<uint8_t>& result)
{
    auto effectiveMaster = masterKey.isEmpty() ? sessionMasterKey().span() : masterKey.span();
    uint8_t kek[kekSize];
    cryptographicallyRandomValues(std::span { kek });
    auto wrappedKEK = CryptoSOS2::aesKeyWrap(effectiveMaster, std::span { kek }, true);
    if (!wrappedKEK || wrappedKEK->size() != wrappedKEKSize) {
        mbedtls_platform_zeroize(kek, sizeof(kek));
        return false;
    }

    Vector<uint8_t> encrypted(key.size());
    uint8_t tag[tagSize];
    GCMContext gcm;
    CryptoSOS2::prepareAES();
    bool ok = !mbedtls_gcm_setkey(&gcm.value, MBEDTLS_CIPHER_ID_AES, kek, kekSize * 8)
        && !mbedtls_gcm_crypt_and_tag(&gcm.value, MBEDTLS_GCM_ENCRYPT, key.size(), zeroIV, sizeof(zeroIV),
            nullptr, 0, key.span().data(), encrypted.mutableSpan().data(), tagSize, tag);
    mbedtls_platform_zeroize(kek, sizeof(kek));
    if (!ok)
        return false;

    result.clear();
    result.reserveInitialCapacity(wrappedKEKSize + tagSize + encrypted.size());
    result.append(wrappedKEK->span());
    result.append(std::span { tag });
    result.append(encrypted.span());
    return true;
}

std::optional<WrappedCryptoKey> readSerializedCryptoKey(const Vector<uint8_t>& wrappedKey)
{
    if (wrappedKey.size() < wrappedKEKSize + tagSize)
        return std::nullopt;
    WrappedCryptoKey parsed;
    auto span = wrappedKey.span();
    memcpy(parsed.wrappedKEK.data(), span.data(), wrappedKEKSize);
    memcpy(parsed.tag.data(), span.subspan(wrappedKEKSize, tagSize).data(), tagSize);
    parsed.encryptedKey = Vector<uint8_t>(span.subspan(wrappedKEKSize + tagSize));
    return parsed;
}

std::optional<Vector<uint8_t>> unwrapCryptoKey(const Vector<uint8_t>& masterKey, const WrappedCryptoKey& wrappedKey)
{
    auto effectiveMaster = masterKey.isEmpty() ? sessionMasterKey().span() : masterKey.span();
    auto kek = CryptoSOS2::aesKeyWrap(effectiveMaster, std::span { wrappedKey.wrappedKEK }, false);
    if (!kek || kek->size() != kekSize)
        return std::nullopt;

    Vector<uint8_t> plaintext(wrappedKey.encryptedKey.size());
    GCMContext gcm;
    CryptoSOS2::prepareAES();
    bool ok = !mbedtls_gcm_setkey(&gcm.value, MBEDTLS_CIPHER_ID_AES, kek->span().data(), kekSize * 8)
        && !mbedtls_gcm_auth_decrypt(&gcm.value, wrappedKey.encryptedKey.size(), zeroIV, sizeof(zeroIV),
            nullptr, 0, wrappedKey.tag.data(), tagSize, wrappedKey.encryptedKey.span().data(), plaintext.mutableSpan().data());
    mbedtls_platform_zeroize(kek->mutableSpan().data(), kek->size());
    if (!ok) {
        mbedtls_platform_zeroize(plaintext.mutableSpan().data(), plaintext.size());
        return std::nullopt;
    }
    return plaintext;
}

} // namespace WebCore
