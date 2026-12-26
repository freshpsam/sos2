#include "config.h"
#include "CryptoClientSOS2.h"

#include "CryptoKey.h"
#include "SerializedScriptValue.h"

namespace WebCore {

std::optional<Vector<uint8_t>> CryptoClientSOS2::serializeAndWrapCryptoKey(CryptoKeyData&& keyData) const
{
    auto key = CryptoKey::create(WTF::move(keyData));
    if (!key || !key->isValid() || key->algorithmIdentifier() == CryptoAlgorithmIdentifier::DEPRECATED_SHA_224)
        return std::nullopt;
    return SerializedScriptValue::serializeCryptoKey(*key);
}

std::optional<Vector<uint8_t>> CryptoClientSOS2::unwrapCryptoKey(const Vector<uint8_t>& serializedKey) const
{
    return serializedKey;
}

} // namespace WebCore
