#pragma once

#include "CryptoKey.h"
#include "ExceptionCode.h"
#include <span>
#include <wtf/Expected.h>

namespace WebCore {

struct JsonWebKey;

// A key of an algorithm whose JWKs have the AKP key type: ML-KEM, ML-DSA and
// the hybrid KEMs of Web Crypto's modern algorithms. It holds the public key
// and, for a private key, the seed both halves come from; the algorithms
// derive and check them, and this class encodes them.
class CryptoKeyAKP final : public CryptoKey {
public:
    static Ref<CryptoKeyAKP> create(CryptoAlgorithmIdentifier, CryptoKeyType, Vector<uint8_t>&& publicKey, Vector<uint8_t>&& seed, bool extractable, CryptoKeyUsageBitmap);

    static bool NODELETE isAKPAlgorithm(CryptoAlgorithmIdentifier);
    static bool NODELETE isKEM(CryptoAlgorithmIdentifier);
    // The usages a public or private key of the algorithm may have.
    static CryptoKeyUsageBitmap NODELETE publicUsages(CryptoAlgorithmIdentifier);
    static CryptoKeyUsageBitmap NODELETE privateUsages(CryptoAlgorithmIdentifier);

    const Vector<uint8_t>& publicKey() const LIFETIME_BOUND { return m_publicKey; }
    // Empty for a public key.
    const Vector<uint8_t>& seed() const LIFETIME_BOUND { return m_seed; }

    // SubjectPublicKeyInfo and PKCS #8 in the seed form ([0] IMPLICIT OCTET
    // STRING), which ML-KEM and ML-DSA have and the hybrid KEMs do not.
    static bool NODELETE hasDER(CryptoAlgorithmIdentifier);
    Vector<uint8_t> exportSpki() const;
    Vector<uint8_t> exportPkcs8() const;
    static std::optional<Vector<uint8_t>> publicKeyFromSpki(CryptoAlgorithmIdentifier, std::span<const uint8_t>);
    // The seed of a PKCS#8 key in the seed form: a NotSupportedError for the expandedKey and
    // both forms, a DataError for anything else.
    static Expected<Vector<uint8_t>, ExceptionCode> seedFromPkcs8(CryptoAlgorithmIdentifier, std::span<const uint8_t>);

    JsonWebKey exportJwk() const;
    // The JWK's public key and seed (none for a public key) once its members
    // agree with the algorithm, the usages and extractable; nullopt if not.
    struct JwkKeys {
        Vector<uint8_t> publicKey;
        std::optional<Vector<uint8_t>> seed;
    };
    static std::optional<JwkKeys> keysFromJwk(CryptoAlgorithmIdentifier, const JsonWebKey&, bool extractable, CryptoKeyUsageBitmap);

private:
    CryptoKeyAKP(CryptoAlgorithmIdentifier, CryptoKeyType, Vector<uint8_t>&& publicKey, Vector<uint8_t>&& seed, bool extractable, CryptoKeyUsageBitmap);

    CryptoKeyClass keyClass() const final { return CryptoKeyClass::AKP; }
    KeyAlgorithm algorithm() const final;
    CryptoKey::Data data() const final;

    Vector<uint8_t> m_publicKey;
    Vector<uint8_t> m_seed;
};

} // namespace WebCore

SPECIALIZE_TYPE_TRAITS_CRYPTO_KEY(CryptoKeyAKP, CryptoKeyClass::AKP)
