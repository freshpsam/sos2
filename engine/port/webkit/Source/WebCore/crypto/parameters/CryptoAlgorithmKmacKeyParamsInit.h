#pragma once

#include <WebCore/BufferSource.h>
#include <WebCore/CryptoAlgorithmParametersInit.h>

namespace WebCore {

struct CryptoAlgorithmKmacKeyParamsInit : CryptoAlgorithmParametersInit {
    std::optional<uint32_t> length;
};

} // namespace WebCore
