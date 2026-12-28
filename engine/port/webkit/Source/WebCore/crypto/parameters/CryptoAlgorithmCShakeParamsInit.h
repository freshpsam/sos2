#pragma once

#include <WebCore/BufferSource.h>
#include <WebCore/CryptoAlgorithmParametersInit.h>

namespace WebCore {

struct CryptoAlgorithmCShakeParamsInit : CryptoAlgorithmParametersInit {
    uint32_t outputLength { 0 };
    std::optional<BufferSource> functionName;
    std::optional<BufferSource> customization;
};

} // namespace WebCore
