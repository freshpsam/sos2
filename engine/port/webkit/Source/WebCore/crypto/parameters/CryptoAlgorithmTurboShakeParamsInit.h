#pragma once

#include <WebCore/BufferSource.h>
#include <WebCore/CryptoAlgorithmParametersInit.h>

namespace WebCore {

struct CryptoAlgorithmTurboShakeParamsInit : CryptoAlgorithmParametersInit {
    uint32_t outputLength { 0 };
    std::optional<uint8_t> domainSeparation;
};

} // namespace WebCore
