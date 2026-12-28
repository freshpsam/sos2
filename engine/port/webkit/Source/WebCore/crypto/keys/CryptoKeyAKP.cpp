#include "config.h"
#include "CryptoKeyAKP.h"

#include "CryptoAlgorithmRegistry.h"
#include "CryptoUtilitiesSOS2.h"
#include "JsonWebKey.h"
#include <wtf/text/Base64.h>

namespace WebCore {

using Identifier = CryptoAlgorithmIdentifier;

// [0] IMPLICIT OCTET STRING, the private keys' seed form.
static constexpr uint8_t seedTag = 0x80;

Ref<CryptoKeyAKP> CryptoKeyAKP::create(CryptoAlgorithmIdentifier identifier, CryptoKeyType type, Vector<uint8_t>&& publicKey, Vector<uint8_t>&& seed, bool extractable, CryptoKeyUsageBitmap usages)
{
    return adoptRef(*new CryptoKeyAKP(identifier, type, WTF::move(publicKey), WTF::move(seed), extractable, usages));
}

CryptoKeyAKP::CryptoKeyAKP(CryptoAlgorithmIdentifier identifier, CryptoKeyType type, Vector<uint8_t>&& publicKey, Vector<uint8_t>&& seed, bool extractable, CryptoKeyUsageBitmap usages)
    : CryptoKey(identifier, type, extractable, usages)
    , m_publicKey(WTF::move(publicKey))
    , m_seed(WTF::move(seed))
{
}

bool CryptoKeyAKP::isAKPAlgorithm(CryptoAlgorithmIdentifier identifier)
{
    return identifier >= Identifier::ML_KEM_512 && identifier <= Identifier::MLKEM1024_P384;
}

bool CryptoKeyAKP::isKEM(CryptoAlgorithmIdentifier identifier)
{
    return isAKPAlgorithm(identifier) && (identifier < Identifier::ML_DSA_44 || identifier > Identifier::ML_DSA_87);
}

CryptoKeyUsageBitmap CryptoKeyAKP::publicUsages(CryptoAlgorithmIdentifier identifier)
{
    return isKEM(identifier) ? CryptoKeyUsageEncapsulateKey | CryptoKeyUsageEncapsulateBits : CryptoKeyUsageVerify;
}

CryptoKeyUsageBitmap CryptoKeyAKP::privateUsages(CryptoAlgorithmIdentifier identifier)
{
    return isKEM(identifier) ? CryptoKeyUsageDecapsulateKey | CryptoKeyUsageDecapsulateBits : CryptoKeyUsageSign;
}

// The NIST object identifiers' DER contents: 2.16.840.1.101.3.4.4.{1,2,3} for
// ML-KEM, 2.16.840.1.101.3.4.3.{17,18,19} for ML-DSA.
static std::optional<std::array<uint8_t, 9>> objectIdentifier(CryptoAlgorithmIdentifier identifier)
{
    auto oid = [](uint8_t arc, uint8_t last) {
        return std::array<uint8_t, 9> { 0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, arc, last };
    };
    switch (identifier) {
    case Identifier::ML_KEM_512:
        return oid(4, 1);
    case Identifier::ML_KEM_768:
        return oid(4, 2);
    case Identifier::ML_KEM_1024:
        return oid(4, 3);
    case Identifier::ML_DSA_44:
        return oid(3, 17);
    case Identifier::ML_DSA_65:
        return oid(3, 18);
    case Identifier::ML_DSA_87:
        return oid(3, 19);
    default:
        return std::nullopt;
    }
}

bool CryptoKeyAKP::hasDER(CryptoAlgorithmIdentifier identifier)
{
    return !!objectIdentifier(identifier);
}

// AlgorithmIdentifier: the OID alone, without parameters.
static Vector<uint8_t> algorithmIdentifierDER(std::span<const uint8_t> oid)
{
    return CryptoSOS2::encodeDER(0x30, CryptoSOS2::encodeDER(0x06, oid).span());
}

static bool isAlgorithm(const CryptoSOS2::KeyInfo& info, std::span<const uint8_t> oid)
{
    return info.parameters.empty() && equalSpans(info.algorithm, oid);
}

Vector<uint8_t> CryptoKeyAKP::exportSpki() const
{
    auto oid = objectIdentifier(algorithmIdentifier());
    RELEASE_ASSERT(oid);
    return CryptoSOS2::encodeSubjectPublicKeyInfo(algorithmIdentifierDER(*oid).span(), m_publicKey.span());
}

Vector<uint8_t> CryptoKeyAKP::exportPkcs8() const
{
    auto oid = objectIdentifier(algorithmIdentifier());
    RELEASE_ASSERT(oid && type() == CryptoKeyType::Private);
    return CryptoSOS2::encodePrivateKeyInfo(algorithmIdentifierDER(*oid).span(), CryptoSOS2::encodeDER(seedTag, m_seed.span()).span());
}

std::optional<Vector<uint8_t>> CryptoKeyAKP::publicKeyFromSpki(CryptoAlgorithmIdentifier identifier, std::span<const uint8_t> data)
{
    auto oid = objectIdentifier(identifier);
    auto info = CryptoSOS2::parseSubjectPublicKeyInfo(data);
    if (!oid || !info || !isAlgorithm(*info, *oid))
        return std::nullopt;
    return Vector<uint8_t> { info->key };
}

Expected<Vector<uint8_t>, ExceptionCode> CryptoKeyAKP::seedFromPkcs8(CryptoAlgorithmIdentifier identifier, std::span<const uint8_t> data)
{
    auto oid = objectIdentifier(identifier);
    if (!oid)
        return makeUnexpected(ExceptionCode::NotSupportedError);
    auto info = CryptoSOS2::parsePrivateKeyInfo(data);
    if (!info || !isAlgorithm(*info, *oid))
        return makeUnexpected(ExceptionCode::DataError);
    // The private key is the seed ([0]), the expanded key (OCTET STRING) or both (SEQUENCE).
    if (auto seed = CryptoSOS2::readOnlyDER(info->key, seedTag))
        return Vector<uint8_t> { *seed };
    if (CryptoSOS2::readOnlyDER(info->key, 0x04))
        return makeUnexpected(ExceptionCode::NotSupportedError);
    if (auto both = CryptoSOS2::readOnlyDER(info->key, 0x30)) {
        CryptoSOS2::DERReader pair(*both);
        if (pair.read(0x04) && pair.read(0x04) && pair.atEnd())
            return makeUnexpected(ExceptionCode::NotSupportedError);
    }
    return makeUnexpected(ExceptionCode::DataError);
}

JsonWebKey CryptoKeyAKP::exportJwk() const
{
    JsonWebKey result;
    result.kty = "AKP"_s;
    result.alg = CryptoAlgorithmRegistry::singleton().name(algorithmIdentifier());
    result.pub = base64URLEncodeToString(m_publicKey.span());
    if (type() == CryptoKeyType::Private)
        result.priv = base64URLEncodeToString(m_seed.span());
    result.key_ops = usages();
    result.usages = usagesBitmap();
    result.ext = extractable();
    return result;
}

auto CryptoKeyAKP::keysFromJwk(CryptoAlgorithmIdentifier identifier, const JsonWebKey& jwk, bool extractable, CryptoKeyUsageBitmap usages) -> std::optional<JwkKeys>
{
    if (jwk.kty != "AKP"_s || jwk.alg != CryptoAlgorithmRegistry::singleton().name(identifier))
        return std::nullopt;
    if (usages && !jwk.use.isEmpty() && jwk.use != (isKEM(identifier) ? "enc"_s : "sig"_s))
        return std::nullopt;
    if (jwk.key_ops && (jwk.usages & usages) != usages)
        return std::nullopt;
    if (jwk.ext && !*jwk.ext && extractable)
        return std::nullopt;
    if (jwk.pub.isNull())
        return std::nullopt;
    auto publicKey = base64URLDecode(jwk.pub);
    if (!publicKey)
        return std::nullopt;
    JwkKeys result { WTF::move(*publicKey), std::nullopt };
    if (!jwk.priv.isNull()) {
        result.seed = base64URLDecode(jwk.priv);
        if (!result.seed)
            return std::nullopt;
    }
    return result;
}

auto CryptoKeyAKP::algorithm() const -> KeyAlgorithm
{
    return CryptoKeyAlgorithm { CryptoAlgorithmRegistry::singleton().name(algorithmIdentifier()) };
}

CryptoKey::Data CryptoKeyAKP::data() const
{
    return CryptoKey::Data {
        CryptoKeyClass::AKP,
        algorithmIdentifier(),
        extractable(),
        usagesBitmap(),
        std::nullopt,
        exportJwk(),
        std::nullopt,
        std::nullopt,
        std::nullopt,
        type()
    };
}

} // namespace WebCore
