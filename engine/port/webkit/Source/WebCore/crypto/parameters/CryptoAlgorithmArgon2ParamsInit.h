#pragma once

#include <WebCore/BufferSource.h>
#include <WebCore/CryptoAlgorithmParametersInit.h>

namespace WebCore {

struct CryptoAlgorithmArgon2ParamsInit : CryptoAlgorithmParametersInit {
    BufferSource nonce;
    uint32_t parallelism { 0 };
    uint32_t memory { 0 };
    uint32_t passes { 0 };
    std::optional<uint8_t> version;
    std::optional<BufferSource> secretValue;
    std::optional<BufferSource> associatedData;
};

} // namespace WebCore
