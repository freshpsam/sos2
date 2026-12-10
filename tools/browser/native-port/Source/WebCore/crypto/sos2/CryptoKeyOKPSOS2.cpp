#include "config.h"
#include "CryptoKeyOKP.h"

#include "CryptoAlgorithmEd25519.h"
#include "CryptoAlgorithmX25519.h"
#include "CryptoKeyPair.h"
#include "CryptoUtilitiesSOS2.h"
#include "Curve25519SOS2.h"
#include <wtf/CryptographicallyRandomNumber.h>
#include <wtf/text/Base64.h>

namespace WebCore {

using namespace CryptoSOS2;

// The keys' AlgorithmIdentifier: an OID alone (RFC 8410), 1.3.101.112 for
// Ed25519 and 1.3.101.110 for X25519.
static std::span<const uint8_t> keyAlgorithm(CryptoKeyOKP::NamedCurve curve)
{
    static constexpr uint8_t ed25519[] = { 0x30, 0x05, 0x06, 0x03, 0x2b, 0x65, 0x70 };
    static constexpr uint8_t x25519[] = { 0x30, 0x05, 0x06, 0x03, 0x2b, 0x65, 0x6e };
    return curve == CryptoKeyOKP::NamedCurve::Ed25519 ? ed25519 : x25519;
}

static bool isKeyAlgorithm(const KeyInfo& info, CryptoKeyOKP::NamedCurve curve)
{
    return equalSpans(info.algorithm, keyAlgorithm(curve).subspan(4)) && info.parameters.empty();
}

static Vector<uint8_t> publicKey(CryptoKeyOKP::NamedCurve curve, const Vector<uint8_t>& privateKey)
{
    Vector<uint8_t> result(32);
    if (curve == CryptoKeyOKP::NamedCurve::Ed25519)
        Curve25519::ed25519PublicKey(result.mutableSpan().first<32>(), privateKey.span().first<32>());
    else
        Curve25519::x25519PublicKey(result.mutableSpan().first<32>(), privateKey.span().first<32>());
    return result;
}

bool CryptoKeyOKP::supportsNamedCurve()
{
    return true;
}

std::optional<CryptoKeyPair> CryptoKeyOKP::platformGeneratePair(CryptoAlgorithmIdentifier identifier, NamedCurve curve, bool extractable, CryptoKeyUsageBitmap usages)
{
    Vector<uint8_t> privateKey(32);
    cryptographicallyRandomValues(privateKey.mutableSpan());
    return CryptoKeyPair {
        create(identifier, curve, CryptoKeyType::Public, publicKey(curve, privateKey), true, usages),
        create(identifier, curve, CryptoKeyType::Private, WTF::move(privateKey), extractable, usages)
    };
}

bool CryptoKeyOKP::platformCheckPairedKeys(CryptoAlgorithmIdentifier, NamedCurve curve, const Vector<uint8_t>& privateKey, const Vector<uint8_t>& publicKey)
{
    return privateKey.size() == 32 && WebCore::publicKey(curve, privateKey) == publicKey;
}

RefPtr<CryptoKeyOKP> CryptoKeyOKP::importSpki(CryptoAlgorithmIdentifier identifier, NamedCurve curve, Vector<uint8_t>&& keyData, bool extractable, CryptoKeyUsageBitmap usages)
{
    auto info = parseSubjectPublicKeyInfo(keyData.span());
    if (!info || !isKeyAlgorithm(*info, curve))
        return nullptr;
    // create() takes keys of exactly 32 bytes.
    return create(identifier, curve, CryptoKeyType::Public, Vector<uint8_t>(info->key), extractable, usages);
}

ExceptionOr<Vector<uint8_t>> CryptoKeyOKP::exportSpki() const
{
    if (type() != CryptoKeyType::Public)
        return Exception { ExceptionCode::InvalidAccessError };
    return encodeSubjectPublicKeyInfo(keyAlgorithm(m_curve), m_data.span());
}

RefPtr<CryptoKeyOKP> CryptoKeyOKP::importPkcs8(CryptoAlgorithmIdentifier identifier, NamedCurve curve, Vector<uint8_t>&& keyData, bool extractable, CryptoKeyUsageBitmap usages)
{
    auto info = parsePrivateKeyInfo(keyData.span());
    if (!info || !isKeyAlgorithm(*info, curve))
        return nullptr;
    // CurvePrivateKey: the key's bytes, in an OCTET STRING of their own.
    DERReader reader(info->key);
    auto key = reader.read(0x04);
    if (!key || !reader.atEnd())
        return nullptr;
    return create(identifier, curve, CryptoKeyType::Private, Vector<uint8_t>(*key), extractable, usages);
}

ExceptionOr<Vector<uint8_t>> CryptoKeyOKP::exportPkcs8() const
{
    if (type() != CryptoKeyType::Private)
        return Exception { ExceptionCode::InvalidAccessError };
    Vector<uint8_t> key;
    appendDER(key, 0x04, m_data.span());
    return encodePrivateKeyInfo(keyAlgorithm(m_curve), key.span());
}

String CryptoKeyOKP::generateJwkD() const
{
    ASSERT(type() == CryptoKeyType::Private);
    return base64URLEncodeToString(m_data.span());
}

String CryptoKeyOKP::generateJwkX() const
{
    if (type() == CryptoKeyType::Public)
        return base64URLEncodeToString(m_data.span());
    return base64URLEncodeToString(publicKey(m_curve, m_data).span());
}

Vector<uint8_t> CryptoKeyOKP::platformExportRaw() const
{
    return m_data;
}

ExceptionOr<Vector<uint8_t>> CryptoAlgorithmEd25519::platformSign(const CryptoKeyOKP& key, const Vector<uint8_t>& data)
{
    Vector<uint8_t> signature(64);
    Curve25519::ed25519Sign(signature.mutableSpan().first<64>(), key.platformKey().span().first<32>(), data.span());
    return signature;
}

ExceptionOr<bool> CryptoAlgorithmEd25519::platformVerify(const CryptoKeyOKP& key, const Vector<uint8_t>& signature, const Vector<uint8_t>& data)
{
    return signature.size() == 64 && Curve25519::ed25519Verify(signature.span().first<64>(), key.platformKey().span().first<32>(), data.span());
}

std::optional<Vector<uint8_t>> CryptoAlgorithmX25519::platformDeriveBits(const CryptoKeyOKP& baseKey, const CryptoKeyOKP& publicKey)
{
    Vector<uint8_t> result(32);
    Curve25519::x25519(result.mutableSpan().first<32>(), baseKey.platformKey().span().first<32>(), publicKey.platformKey().span().first<32>());
    // A small-order public key gives all zeros, which RFC 7748 says to refuse.
    uint8_t bits = 0;
    for (auto byte : result)
        bits |= byte;
    if (!bits)
        return std::nullopt;
    return result;
}

} // namespace WebCore
