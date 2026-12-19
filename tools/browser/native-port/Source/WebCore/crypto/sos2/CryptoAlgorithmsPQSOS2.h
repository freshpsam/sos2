#pragma once

#include "CryptoAlgorithmIdentifier.h"
#include <wtf/Ref.h>

namespace WebCore {

class CryptoAlgorithm;

// ML-KEM, ML-DSA and the hybrid KEMs (Web Crypto's modern algorithms) on
// MLKEMSOS2, MLDSASOS2 and HybridKEMSOS2: identifier is one of theirs.
Ref<CryptoAlgorithm> createPostQuantumAlgorithm(CryptoAlgorithmIdentifier);

template<CryptoAlgorithmIdentifier identifier>
Ref<CryptoAlgorithm> createPostQuantumAlgorithm()
{
    return createPostQuantumAlgorithm(identifier);
}

} // namespace WebCore
