#pragma once

#include "CryptoAlgorithmAesGcmParams.h"
#include "CryptoAlgorithmArgon2ParamsInit.h"
#include "CryptoAlgorithmCShakeParamsInit.h"
#include "CryptoAlgorithmContextParamsInit.h"
#include "CryptoAlgorithmKmacKeyParamsInit.h"
#include "CryptoAlgorithmParameters.h"
#include "CryptoAlgorithmTurboShakeParamsInit.h"
#include "ExceptionCode.h"
#include <wtf/Vector.h>

// The parameters of Web Crypto's modern algorithms and of Ed448, their byte
// strings copied as they are normalized, and the rules the algorithms check
// them by, which SubtleCrypto.supports() follows too.
// https://wicg.github.io/webcrypto-modern-algos/
namespace WebCore {

inline Vector<uint8_t> copyOptionalBufferSource(const std::optional<BufferSource>& source)
{
    if (!source)
        return { };
    return source->span();
}

// cSHAKE, KangarooTwelve (no functionName) and KMAC (no functionName). Lengths are in bits.
class CryptoAlgorithmCShakeParams final : public CryptoAlgorithmParameters {
public:
    size_t outputLength;
    Vector<uint8_t> functionName;
    Vector<uint8_t> customization;

    CryptoAlgorithmCShakeParams(CryptoAlgorithmIdentifier identifier, CryptoAlgorithmCShakeParamsInit init)
        : CryptoAlgorithmParameters { identifier, WTF::move(init) }
        , outputLength { init.outputLength }
        , functionName { copyOptionalBufferSource(init.functionName) }
        , customization { copyOptionalBufferSource(init.customization) }
    {
    }

    Class parametersClass() const final { return Class::CShakeParams; }
};

class CryptoAlgorithmTurboShakeParams final : public CryptoAlgorithmParameters {
public:
    size_t outputLength;
    uint8_t domainSeparation;

    CryptoAlgorithmTurboShakeParams(CryptoAlgorithmIdentifier identifier, CryptoAlgorithmTurboShakeParamsInit init)
        : CryptoAlgorithmParameters { identifier, WTF::move(init) }
        , outputLength { init.outputLength }
        , domainSeparation { init.domainSeparation.value_or(0x1F) }
    {
    }

    Class parametersClass() const final { return Class::TurboShakeParams; }
};

// KmacKeyGenParams and KmacImportParams.
class CryptoAlgorithmKmacKeyParams final : public CryptoAlgorithmParameters {
public:
    std::optional<size_t> length;

    CryptoAlgorithmKmacKeyParams(CryptoAlgorithmIdentifier identifier, std::optional<size_t> length)
        : CryptoAlgorithmParameters { identifier }
        , length { length }
    {
    }

    CryptoAlgorithmKmacKeyParams(CryptoAlgorithmIdentifier identifier, CryptoAlgorithmKmacKeyParamsInit init)
        : CryptoAlgorithmParameters { identifier, WTF::move(init) }
        , length { init.length }
    {
    }

    Class parametersClass() const final { return Class::KmacKeyParams; }
};

class CryptoAlgorithmArgon2Params final : public CryptoAlgorithmParameters {
public:
    Vector<uint8_t> nonce;
    uint32_t parallelism;
    uint32_t memory;
    uint32_t passes;
    uint8_t version;
    Vector<uint8_t> secretValue;
    Vector<uint8_t> associatedData;

    CryptoAlgorithmArgon2Params(CryptoAlgorithmIdentifier identifier, CryptoAlgorithmArgon2ParamsInit init)
        : CryptoAlgorithmParameters { identifier, WTF::move(init) }
        , nonce { init.nonce.span() }
        , parallelism { init.parallelism }
        , memory { init.memory }
        , passes { init.passes }
        , version { init.version.value_or(0x13) }
        , secretValue { copyOptionalBufferSource(init.secretValue) }
        , associatedData { copyOptionalBufferSource(init.associatedData) }
    {
    }

    Class parametersClass() const final { return Class::Argon2Params; }

    // With a length in bits to derive: version 1.3 alone, and at least 8 KiB of memory a lane.
    bool areValid(std::optional<size_t> length) const
    {
        uint64_t lanes = parallelism;
        return length && *length >= 32 && !(*length % 8) && version == 0x13
            && lanes && lanes < 1 << 24 && memory >= 8 * lanes && passes;
    }
};

class CryptoAlgorithmContextParams final : public CryptoAlgorithmParameters {
public:
    Vector<uint8_t> context;

    CryptoAlgorithmContextParams(CryptoAlgorithmIdentifier identifier, CryptoAlgorithmContextParamsInit init)
        : CryptoAlgorithmParameters { identifier, WTF::move(init) }
        , context { copyOptionalBufferSource(init.context) }
    {
    }

    Class parametersClass() const final { return Class::ContextParams; }
};

} // namespace WebCore

SPECIALIZE_TYPE_TRAITS_CRYPTO_ALGORITHM_PARAMETERS(CShakeParams)
SPECIALIZE_TYPE_TRAITS_CRYPTO_ALGORITHM_PARAMETERS(TurboShakeParams)
SPECIALIZE_TYPE_TRAITS_CRYPTO_ALGORITHM_PARAMETERS(KmacKeyParams)
SPECIALIZE_TYPE_TRAITS_CRYPTO_ALGORITHM_PARAMETERS(Argon2Params)
SPECIALIZE_TYPE_TRAITS_CRYPTO_ALGORITHM_PARAMETERS(ContextParams)

namespace WebCore {

// AES-OCB's or ChaCha20-Poly1305's tag size in bytes, or 0 for a nonce or tag length it refuses.
inline size_t aeadTagSize(const CryptoAlgorithmAesGcmParams& parameters)
{
    auto tagLength = parameters.tagLength.value_or(128);
    auto nonceSize = parameters.ivVector().size();
    if (parameters.identifier == CryptoAlgorithmIdentifier::ChaCha20_Poly1305)
        return nonceSize == 12 && tagLength == 128 ? 16 : 0;
    return nonceSize && nonceSize <= 15 && (tagLength == 64 || tagLength == 96 || tagLength == 128) ? tagLength / 8 : 0;
}

// The error a digest's parameters bring: SOS2 keeps cSHAKE's output in whole bytes, KangarooTwelve and
// TurboSHAKE take whole bytes and not none, and TurboSHAKE a domain separation of 1 to 0x7F.
inline std::optional<ExceptionCode> digestParametersError(const CryptoAlgorithmParameters& parameters)
{
    switch (parameters.identifier) {
    case CryptoAlgorithmIdentifier::cSHAKE128:
    case CryptoAlgorithmIdentifier::cSHAKE256:
        if (downcast<CryptoAlgorithmCShakeParams>(parameters).outputLength % 8)
            return ExceptionCode::NotSupportedError;
        return std::nullopt;
    case CryptoAlgorithmIdentifier::KT128:
    case CryptoAlgorithmIdentifier::KT256: {
        auto outputLength = downcast<CryptoAlgorithmCShakeParams>(parameters).outputLength;
        if (!outputLength || outputLength % 8)
            return ExceptionCode::OperationError;
        return std::nullopt;
    }
    case CryptoAlgorithmIdentifier::TurboSHAKE128:
    case CryptoAlgorithmIdentifier::TurboSHAKE256: {
        auto& turboShake = downcast<CryptoAlgorithmTurboShakeParams>(parameters);
        if (!turboShake.outputLength || turboShake.outputLength % 8 || !turboShake.domainSeparation || turboShake.domainSeparation > 0x7F)
            return ExceptionCode::OperationError;
        return std::nullopt;
    }
    default:
        return std::nullopt;
    }
}

} // namespace WebCore
