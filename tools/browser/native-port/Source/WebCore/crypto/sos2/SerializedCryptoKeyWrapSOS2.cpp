#include "config.h"
#include "SerializedCryptoKeyWrap.h"

#include "WrappedCryptoKey.h"

namespace WebCore {

// As on WebKit's GCrypt and OpenSSL ports there is no master key: serialized
// keys are stored as they are. A page's process holds its keys anyway.
std::optional<Vector<uint8_t>> defaultWebCryptoMasterKey()
{
    return std::nullopt;
}

bool wrapSerializedCryptoKey(const Vector<uint8_t>&, const Vector<uint8_t>& key, Vector<uint8_t>& result)
{
    result = key;
    return true;
}

std::optional<WrappedCryptoKey> readSerializedCryptoKey(const Vector<uint8_t>& wrappedKey)
{
    return WrappedCryptoKey { { }, wrappedKey, { } };
}

std::optional<Vector<uint8_t>> unwrapCryptoKey(const Vector<uint8_t>&, const WrappedCryptoKey& wrappedKey)
{
    return wrappedKey.encryptedKey;
}

} // namespace WebCore
