#pragma once

#include <WebCore/BufferSource.h>
#include <WebCore/CryptoAlgorithmParametersInit.h>

namespace WebCore {

struct CryptoAlgorithmContextParamsInit : CryptoAlgorithmParametersInit {
    std::optional<BufferSource> context;
};

} // namespace WebCore
