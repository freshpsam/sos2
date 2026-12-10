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
    Vector<uint8_t> wrappedKey;
    if (!wrapSerializedCryptoKey({ }, SerializedScriptValue::serializeCryptoKey(*key), wrappedKey))
        return std::nullopt;
    return wrappedKey;
}

std::optional<Vector<uint8_t>> CryptoClientSOS2::unwrapCryptoKey(const Vector<uint8_t>& wrappedKey) const
{
    auto key = readSerializedCryptoKey(wrappedKey);
    if (!key)
        return std::nullopt;
    return WebCore::unwrapCryptoKey({ }, *key);
}

} // namespace WebCore
