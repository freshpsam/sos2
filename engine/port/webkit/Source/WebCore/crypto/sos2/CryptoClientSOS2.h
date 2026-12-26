#pragma once

#include "CryptoClient.h"

namespace WebCore {

// Lets pages put CryptoKeys in structured clones (postMessage, IndexedDB).
// Does in the page's process what WebKit's UI process does for its web
// processes: rebuilds the key from its data, checks it and serializes it. It
// encrypts nothing: a page's messages and databases never leave its process.
class CryptoClientSOS2 final : public CryptoClient {
    WTF_MAKE_TZONE_ALLOCATED_INLINE(CryptoClientSOS2);
public:
    std::optional<Vector<uint8_t>> serializeAndWrapCryptoKey(CryptoKeyData&&) const final;
    std::optional<Vector<uint8_t>> unwrapCryptoKey(const Vector<uint8_t>&) const final;
};

} // namespace WebCore
