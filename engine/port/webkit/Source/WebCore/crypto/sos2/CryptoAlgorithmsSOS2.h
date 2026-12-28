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

// ML-KEM, ML-DSA and the hybrid KEMs among them, on MLKEMSOS2, MLDSASOS2 and
// HybridKEMSOS2: identifier is one of theirs.
Ref<CryptoAlgorithm> createPostQuantumAlgorithm(CryptoAlgorithmIdentifier);

template<CryptoAlgorithmIdentifier identifier>
Ref<CryptoAlgorithm> createPostQuantumAlgorithm()
{
    return createPostQuantumAlgorithm(identifier);
}

} // namespace WebCore
