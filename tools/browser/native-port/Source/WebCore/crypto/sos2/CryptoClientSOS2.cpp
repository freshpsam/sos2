#include "config.h"
#include "CryptoClientSOS2.h"

#include "CryptoKey.h"
#include "SerializedCryptoKeyWrap.h"
#include "SerializedScriptValue.h"
#include "WrappedCryptoKey.h"

namespace WebCore {

std::optional<Vector<uint8_t>> CryptoClientSOS2::serializeAndWrapCryptoKey(CryptoKeyData&& keyData) const
{
    auto key = CryptoKey::create(WTF::move(keyData));
    if (!key || !key->isValid() || key->algorithmIdentifier() == CryptoAlgorithmIdentifier::DEPRECATED_SHA_224)
        return std::nullopt;
    auto masterKey = defaultWebCryptoMasterKey();
    if (!masterKey)
        return std::nullopt;
    Vector<uint8_t> wrappedKey;
    if (!wrapSerializedCryptoKey(*masterKey, SerializedScriptValue::serializeCryptoKey(*key), wrappedKey))
        return std::nullopt;
    return wrappedKey;
}

std::optional<Vector<uint8_t>> CryptoClientSOS2::unwrapCryptoKey(const Vector<uint8_t>& wrappedKey) const
{
    auto masterKey = defaultWebCryptoMasterKey();
    auto key = readSerializedCryptoKey(wrappedKey);
    if (!masterKey || !key)
        return std::nullopt;
    return WebCore::unwrapCryptoKey(*masterKey, *key);
}

} // namespace WebCore
