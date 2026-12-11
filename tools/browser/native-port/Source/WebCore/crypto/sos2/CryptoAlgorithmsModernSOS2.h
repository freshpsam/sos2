#pragma once

#include "CryptoAlgorithmIdentifier.h"
#include <span>
#include <wtf/Ref.h>
#include <wtf/text/ASCIILiteral.h>

namespace WebCore {

class CryptoAlgorithm;

// The algorithms of Web Crypto's modern algorithms and secure curves
// (https://wicg.github.io/webcrypto-modern-algos/), which the registry adds to
// the standard ones.
struct ModernCryptoAlgorithm {
    ASCIILiteral name;
    CryptoAlgorithmIdentifier identifier;
    Ref<CryptoAlgorithm> (*create)();
};

std::span<const ModernCryptoAlgorithm> modernCryptoAlgorithms();

} // namespace WebCore
