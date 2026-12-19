#include "config.h"
#include "CryptoKeyEC.h"

#include "CryptoAlgorithmECDH.h"
#include "CryptoAlgorithmECDSA.h"
#include "CryptoAlgorithmEcdsaParams.h"
#include "CryptoKeyPair.h"
#include "CryptoUtilitiesSOS2.h"
#include "JsonWebKey.h"
#include <mbedtls/ecdh.h>
#include <mbedtls/ecdsa.h>
#include <wtf/text/Base64.h>

namespace WebCore {

using namespace CryptoSOS2;
using ECGroup = Scoped<mbedtls_ecp_group, mbedtls_ecp_group_init, mbedtls_ecp_group_free>;
using ECPoint = Scoped<mbedtls_ecp_point, mbedtls_ecp_point_init, mbedtls_ecp_point_free>;

// A key, as CryptoKeyEC.h describes it, read back into Mbed TLS.
struct LoadedECKey {
    ECGroup group;
    ECPoint point;
    MPI scalar;
};

static size_t fieldSize(CryptoKeyEC::NamedCurve curve)
{
    switch (curve) {
    case CryptoKeyEC::NamedCurve::P256:
        return 32;
    case CryptoKeyEC::NamedCurve::P384:
        return 48;
    case CryptoKeyEC::NamedCurve::P521:
        return 66;
    }
    RELEASE_ASSERT_NOT_REACHED();
}

static size_t pointSize(CryptoKeyEC::NamedCurve curve)
{
    return 1 + 2 * fieldSize(curve);
}

static bool loadGroup(ECGroup& group, CryptoKeyEC::NamedCurve curve)
{
    auto identifier = curve == CryptoKeyEC::NamedCurve::P256 ? MBEDTLS_ECP_DP_SECP256R1 : curve == CryptoKeyEC::NamedCurve::P384 ? MBEDTLS_ECP_DP_SECP384R1 : MBEDTLS_ECP_DP_SECP521R1;
    return !mbedtls_ecp_group_load(&group.value, identifier);
}

// The curve's OBJECT IDENTIFIER element, the parameters of its keys' algorithm.
static std::span<const uint8_t> curveIdentifier(CryptoKeyEC::NamedCurve curve)
{
    static constexpr uint8_t p256[] = { 0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07 };
    static constexpr uint8_t p384[] = { 0x06, 0x05, 0x2b, 0x81, 0x04, 0x00, 0x22 };
    static constexpr uint8_t p521[] = { 0x06, 0x05, 0x2b, 0x81, 0x04, 0x00, 0x23 };
    if (curve == CryptoKeyEC::NamedCurve::P256)
        return p256;
    return curve == CryptoKeyEC::NamedCurve::P384 ? std::span<const uint8_t> { p384 } : std::span<const uint8_t> { p521 };
}

static constexpr uint8_t ecPublicKey[] = { 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01 };

static Vector<uint8_t> keyAlgorithm(CryptoKeyEC::NamedCurve curve)
{
    Vector<uint8_t> contents;
    appendDER(contents, 0x06, std::span { ecPublicKey });
    contents.append(curveIdentifier(curve));
    Vector<uint8_t> result;
    appendDER(result, 0x30, contents.span());
    return result;
}

// id-ecPublicKey on the key's curve, or for ECDH also id-ecDH (RFC 5480).
static bool isKeyAlgorithm(const KeyInfo& info, CryptoAlgorithmIdentifier identifier, CryptoKeyEC::NamedCurve curve)
{
    static constexpr uint8_t ecDH[] = { 0x2b, 0x81, 0x04, 0x01, 0x0c };
    return (equalSpans(info.algorithm, std::span { ecPublicKey }) || (identifier == CryptoAlgorithmIdentifier::ECDH && equalSpans(info.algorithm, std::span { ecDH })))
        && equalSpans(info.parameters, curveIdentifier(curve));
}

static bool load(LoadedECKey& key, const CryptoKeyEC& cryptoKey)
{
    auto& data = cryptoKey.platformKey();
    size_t size = pointSize(cryptoKey.namedCurve());
    return loadGroup(key.group, cryptoKey.namedCurve())
        && !mbedtls_ecp_point_read_binary(&key.group.value, &key.point.value, data.span().data(), size)
        && !mbedtls_mpi_read_binary(&key.scalar.value, data.subspan(size).data(), data.size() - size);
}

// 04 || X || Y, then d for private keys, padded to the field size.
static std::optional<Vector<uint8_t>> keyData(const ECGroup& group, const mbedtls_ecp_point& point, const mbedtls_mpi* scalar, CryptoKeyEC::NamedCurve curve)
{
    size_t size = pointSize(curve);
    Vector<uint8_t> result(size + (scalar ? fieldSize(curve) : 0));
    size_t length;
    if (mbedtls_ecp_point_write_binary(&group.value, &point, MBEDTLS_ECP_PF_UNCOMPRESSED, &length, result.mutableSpan().data(), size) || length != size
        || (scalar && mbedtls_mpi_write_binary(scalar, result.mutableSpan().subspan(size).data(), fieldSize(curve))))
        return std::nullopt;
    return result;
}

// Takes a public point in any form Mbed TLS reads (uncompressed or compressed)
// and a private scalar. With both, the point must be the scalar's; without a
// point, the scalar's is worked out.
static RefPtr<CryptoKeyEC> importKey(CryptoAlgorithmIdentifier identifier, CryptoKeyEC::NamedCurve curve, std::span<const uint8_t> point, std::span<const uint8_t> scalar, bool extractable, CryptoKeyUsageBitmap usages)
{
    ECGroup group;
    ECPoint publicPoint;
    ECPoint computedPoint;
    MPI d;
    if (!loadGroup(group, curve) || scalar.size() > fieldSize(curve) || (point.empty() && scalar.empty()))
        return nullptr;
    if (!point.empty() && (mbedtls_ecp_point_read_binary(&group.value, &publicPoint.value, point.data(), point.size()) || mbedtls_ecp_check_pubkey(&group.value, &publicPoint.value)))
        return nullptr;
    if (!scalar.empty()) {
        if (mbedtls_mpi_read_binary(&d.value, scalar.data(), scalar.size()) || mbedtls_ecp_check_privkey(&group.value, &d.value)
            || mbedtls_ecp_mul(&group.value, &computedPoint.value, &d.value, &group.value.G, randomBytes, nullptr)
            || (!point.empty() && mbedtls_ecp_point_cmp(&publicPoint.value, &computedPoint.value)))
            return nullptr;
    }
    auto data = keyData(group, scalar.empty() ? publicPoint.value : computedPoint.value, scalar.empty() ? nullptr : &d.value, curve);
    if (!data)
        return nullptr;
    return CryptoKeyEC::create(identifier, curve, scalar.empty() ? CryptoKeyType::Public : CryptoKeyType::Private, WTF::move(*data), extractable, usages);
}

size_t CryptoKeyEC::keySizeInBits() const
{
    return m_curve == NamedCurve::P521 ? 521 : fieldSize(m_curve) * 8;
}

bool CryptoKeyEC::platformSupportedCurve(NamedCurve)
{
    return true;
}

std::optional<CryptoKeyPair> CryptoKeyEC::platformGeneratePair(CryptoAlgorithmIdentifier identifier, NamedCurve curve, bool extractable, CryptoKeyUsageBitmap usages)
{
    ECGroup group;
    ECPoint point;
    MPI d;
    if (!loadGroup(group, curve) || mbedtls_ecp_gen_keypair(&group.value, &d.value, &point.value, randomBytes, nullptr))
        return std::nullopt;
    auto privateKey = keyData(group, point.value, &d.value, curve);
    if (!privateKey)
        return std::nullopt;
    Vector<uint8_t> publicKey(privateKey->span().first(pointSize(curve)));
    return CryptoKeyPair {
        create(identifier, curve, CryptoKeyType::Public, WTF::move(publicKey), true, usages),
        create(identifier, curve, CryptoKeyType::Private, WTF::move(*privateKey), extractable, usages)
    };
}

RefPtr<CryptoKeyEC> CryptoKeyEC::platformImportRaw(CryptoAlgorithmIdentifier identifier, NamedCurve curve, Vector<uint8_t>&& keyData, bool extractable, CryptoKeyUsageBitmap usages)
{
    return importKey(identifier, curve, keyData.span(), { }, extractable, usages);
}

RefPtr<CryptoKeyEC> CryptoKeyEC::platformImportJWKPublic(CryptoAlgorithmIdentifier identifier, NamedCurve curve, Vector<uint8_t>&& x, Vector<uint8_t>&& y, bool extractable, CryptoKeyUsageBitmap usages)
{
    // Coordinates take the whole field size (RFC 7518, 6.2.1.2).
    if (x.size() != fieldSize(curve) || y.size() != fieldSize(curve))
        return nullptr;
    Vector<uint8_t> point { 0x04 };
    point.appendVector(x);
    point.appendVector(y);
    return importKey(identifier, curve, point.span(), { }, extractable, usages);
}

RefPtr<CryptoKeyEC> CryptoKeyEC::platformImportJWKPrivate(CryptoAlgorithmIdentifier identifier, NamedCurve curve, Vector<uint8_t>&& x, Vector<uint8_t>&& y, Vector<uint8_t>&& d, bool extractable, CryptoKeyUsageBitmap usages)
{
    if (x.size() != fieldSize(curve) || y.size() != fieldSize(curve) || d.size() != fieldSize(curve))
        return nullptr;
    Vector<uint8_t> point { 0x04 };
    point.appendVector(x);
    point.appendVector(y);
    return importKey(identifier, curve, point.span(), d.span(), extractable, usages);
}

RefPtr<CryptoKeyEC> CryptoKeyEC::platformImportSpki(CryptoAlgorithmIdentifier identifier, NamedCurve curve, Vector<uint8_t>&& keyData, bool extractable, CryptoKeyUsageBitmap usages)
{
    auto info = parseSubjectPublicKeyInfo(keyData.span());
    if (!info || !isKeyAlgorithm(*info, identifier, curve) || info->key.empty())
        return nullptr;
    return importKey(identifier, curve, info->key, { }, extractable, usages);
}

RefPtr<CryptoKeyEC> CryptoKeyEC::platformImportPkcs8(CryptoAlgorithmIdentifier identifier, NamedCurve curve, Vector<uint8_t>&& keyData, bool extractable, CryptoKeyUsageBitmap usages)
{
    auto info = parsePrivateKeyInfo(keyData.span());
    if (!info || !isKeyAlgorithm(*info, identifier, curve))
        return nullptr;
    // ECPrivateKey (RFC 5915): version 1, d, then the curve and the public key, both optional.
    DERReader outer(info->key);
    auto sequence = outer.read(0x30);
    if (!sequence || !outer.atEnd())
        return nullptr;
    DERReader reader(*sequence);
    auto version = reader.read(0x02);
    auto scalar = reader.read(0x04);
    if (!version || version->size() != 1 || version->front() != 1 || !scalar || scalar->empty())
        return nullptr;
    if (auto parameters = reader.read(0xa0); parameters && !equalSpans(*parameters, curveIdentifier(curve)))
        return nullptr;
    std::span<const uint8_t> point;
    if (auto publicKey = reader.read(0xa1)) {
        DERReader bits(*publicKey);
        auto bitString = bits.read(0x03);
        if (!bitString || bitString->size() < 2 || bitString->front() || !bits.atEnd())
            return nullptr;
        point = bitString->subspan(1);
    }
    if (!reader.atEnd())
        return nullptr;
    return importKey(identifier, curve, point, *scalar, extractable, usages);
}

Vector<uint8_t> CryptoKeyEC::platformExportRaw() const
{
    return m_platformKey.span().first(pointSize(m_curve));
}

bool CryptoKeyEC::platformAddFieldElements(JsonWebKey& jwk) const
{
    size_t size = fieldSize(m_curve);
    jwk.x = base64URLEncodeToString(m_platformKey.subspan(1, size));
    jwk.y = base64URLEncodeToString(m_platformKey.subspan(1 + size, size));
    if (type() == Type::Private)
        jwk.d = base64URLEncodeToString(m_platformKey.subspan(pointSize(m_curve)));
    return true;
}

Vector<uint8_t> CryptoKeyEC::platformExportSpki() const
{
    return encodeSubjectPublicKeyInfo(keyAlgorithm(m_curve).span(), m_platformKey.span().first(pointSize(m_curve)));
}

Vector<uint8_t> CryptoKeyEC::platformExportPkcs8() const
{
    size_t size = pointSize(m_curve);
    static constexpr uint8_t version[] = { 0x02, 0x01, 0x01 };
    Vector<uint8_t> bits { 0x00 };
    bits.append(m_platformKey.span().first(size));
    Vector<uint8_t> publicKey;
    appendDER(publicKey, 0x03, bits.span());
    Vector<uint8_t> contents(std::span { version });
    appendDER(contents, 0x04, m_platformKey.subspan(size));
    appendDER(contents, 0xa1, publicKey.span());
    Vector<uint8_t> key;
    appendDER(key, 0x30, contents.span());
    return encodePrivateKeyInfo(keyAlgorithm(m_curve).span(), key.span());
}

ExceptionOr<Vector<uint8_t>> CryptoAlgorithmECDSA::platformSign(const CryptoAlgorithmEcdsaParams& parameters, const CryptoKeyEC& key, const Vector<uint8_t>& data)
{
    // r || s, each padded to the field size.
    size_t size = fieldSize(key.namedCurve());
    auto digest = CryptoSOS2::digest(digestInfo(parameters.hashIdentifier), data.span());
    LoadedECKey loaded;
    MPI r, s;
    Vector<uint8_t> signature(2 * size);
    if (!digest || !load(loaded, key)
        || mbedtls_ecdsa_sign(&loaded.group.value, &r.value, &s.value, &loaded.scalar.value, digest->span().data(), digest->size(), randomBytes, nullptr)
        || mbedtls_mpi_write_binary(&r.value, signature.mutableSpan().data(), size) || mbedtls_mpi_write_binary(&s.value, signature.mutableSpan().subspan(size).data(), size))
        return Exception { ExceptionCode::OperationError };
    return signature;
}

ExceptionOr<bool> CryptoAlgorithmECDSA::platformVerify(const CryptoAlgorithmEcdsaParams& parameters, const CryptoKeyEC& key, const Vector<uint8_t>& signature, const Vector<uint8_t>& data)
{
    size_t size = fieldSize(key.namedCurve());
    auto digest = CryptoSOS2::digest(digestInfo(parameters.hashIdentifier), data.span());
    LoadedECKey loaded;
    MPI r, s;
    if (!digest || !load(loaded, key))
        return Exception { ExceptionCode::OperationError };
    if (signature.size() != 2 * size || mbedtls_mpi_read_binary(&r.value, signature.span().data(), size) || mbedtls_mpi_read_binary(&s.value, signature.subspan(size).data(), size))
        return false;
    return !mbedtls_ecdsa_verify(&loaded.group.value, digest->span().data(), digest->size(), &loaded.point.value, &r.value, &s.value);
}

std::optional<Vector<uint8_t>> CryptoAlgorithmECDH::platformDeriveBits(const CryptoKeyEC& baseKey, const CryptoKeyEC& publicKey)
{
    // The shared point's X, padded to the field size.
    LoadedECKey base;
    LoadedECKey peer;
    MPI secret;
    Vector<uint8_t> result(fieldSize(baseKey.namedCurve()));
    if (!load(base, baseKey) || !load(peer, publicKey)
        || mbedtls_ecdh_compute_shared(&base.group.value, &secret.value, &peer.point.value, &base.scalar.value, randomBytes, nullptr)
        || mbedtls_mpi_write_binary(&secret.value, result.mutableSpan().data(), result.size()))
        return std::nullopt;
    return result;
}

} // namespace WebCore
