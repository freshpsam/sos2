#include "config.h"
#include "CryptoAlgorithmsPQSOS2.h"

#include "CryptoAlgorithm.h"
#include "CryptoAlgorithmModernParams.h"
#include "CryptoKeyAKP.h"
#include "ExceptionOr.h"
#include "HybridKEMSOS2.h"
#include "JsonWebKey.h"
#include "MLDSASOS2.h"
#include "MLKEMSOS2.h"
#include "ScriptExecutionContext.h"
#include <wtf/CryptographicallyRandomNumber.h>

namespace WebCore {

namespace {

using Identifier = CryptoAlgorithmIdentifier;

constexpr size_t sharedSecretSize = 32;

static bool isMLKEM(Identifier identifier)
{
    return identifier >= Identifier::ML_KEM_512 && identifier <= Identifier::ML_KEM_1024;
}

static bool isMLDSA(Identifier identifier)
{
    return identifier >= Identifier::ML_DSA_44 && identifier <= Identifier::ML_DSA_87;
}

static MLKEM::Parameters mlkemParameters(Identifier identifier)
{
    static constexpr MLKEM::Parameters parameters[] = { MLKEM::Parameters::MLKEM512, MLKEM::Parameters::MLKEM768, MLKEM::Parameters::MLKEM1024 };
    return parameters[static_cast<size_t>(identifier) - static_cast<size_t>(Identifier::ML_KEM_512)];
}

static MLDSA::Parameters mldsaParameters(Identifier identifier)
{
    static constexpr MLDSA::Parameters parameters[] = { MLDSA::Parameters::MLDSA44, MLDSA::Parameters::MLDSA65, MLDSA::Parameters::MLDSA87 };
    return parameters[static_cast<size_t>(identifier) - static_cast<size_t>(Identifier::ML_DSA_44)];
}

static HybridKEM::Kind hybridKind(Identifier identifier)
{
    static constexpr HybridKEM::Kind kinds[] = { HybridKEM::Kind::MLKEM768_P256, HybridKEM::Kind::MLKEM768_X25519, HybridKEM::Kind::MLKEM1024_P384 };
    return kinds[static_cast<size_t>(identifier) - static_cast<size_t>(Identifier::MLKEM768_P256)];
}

static size_t seedSize(Identifier identifier)
{
    if (isMLKEM(identifier))
        return MLKEM::seedSize;
    if (isMLDSA(identifier))
        return MLDSA::seedSize;
    return HybridKEM::seedSize;
}

static size_t publicKeySize(Identifier identifier)
{
    if (isMLKEM(identifier))
        return MLKEM::publicKeySize(mlkemParameters(identifier));
    if (isMLDSA(identifier))
        return MLDSA::publicKeySize(mldsaParameters(identifier));
    return HybridKEM::publicKeySize(hybridKind(identifier));
}

static size_t ciphertextSize(Identifier identifier)
{
    if (isMLKEM(identifier))
        return MLKEM::ciphertextSize(mlkemParameters(identifier));
    return HybridKEM::ciphertextSize(hybridKind(identifier));
}

// The seed's size is the algorithm's.
static Vector<uint8_t> publicKeyFromSeed(Identifier identifier, std::span<const uint8_t> seed)
{
    Vector<uint8_t> publicKey(publicKeySize(identifier));
    if (isMLKEM(identifier))
        MLKEM::publicKeyFromSeed(mlkemParameters(identifier), publicKey.mutableSpan(), seed.first<MLKEM::seedSize>());
    else if (isMLDSA(identifier))
        MLDSA::publicKeyFromSeed(mldsaParameters(identifier), publicKey.mutableSpan(), seed.first<MLDSA::seedSize>());
    else
        HybridKEM::publicKeyFromSeed(hybridKind(identifier), publicKey.mutableSpan(), seed.first<HybridKEM::seedSize>());
    return publicKey;
}

// ML-KEM, ML-DSA and the hybrid KEMs: https://wicg.github.io/webcrypto-modern-algos/
class AKPAlgorithm final : public CryptoAlgorithm {
public:
    explicit AKPAlgorithm(Identifier identifier)
        : m_identifier(identifier)
    {
    }

private:
    Identifier identifier() const final { return m_identifier; }
    void generateKey(const CryptoAlgorithmParameters&, bool extractable, CryptoKeyUsageBitmap, KeyOrKeyPairCallback&&, ExceptionCallback&&, ScriptExecutionContext&) final;
    void importKey(CryptoKeyFormat, KeyData&&, const CryptoAlgorithmParameters&, bool extractable, CryptoKeyUsageBitmap, KeyCallback&&, ExceptionCallback&&) final;
    void importSeed(Vector<uint8_t>&&, bool extractable, CryptoKeyUsageBitmap, KeyCallback&&, ExceptionCallback&&) final;
    void exportKey(CryptoKeyFormat, Ref<CryptoKey>&&, KeyDataCallback&&, ExceptionCallback&&) final;
    void encapsulate(Ref<CryptoKey>&&, VectorCallback&&, ExceptionCallback&&, ScriptExecutionContext&, WorkQueue&) final;
    void decapsulate(Ref<CryptoKey>&&, Vector<uint8_t>&& ciphertext, VectorCallback&&, ExceptionCallback&&, ScriptExecutionContext&, WorkQueue&) final;
    void sign(const CryptoAlgorithmParameters&, Ref<CryptoKey>&&, Vector<uint8_t>&&, VectorCallback&&, ExceptionCallback&&, ScriptExecutionContext&, WorkQueue&) final;
    void doVerify(const CryptoAlgorithmParameters&, Ref<CryptoKey>&&, Vector<uint8_t>&& signature, Vector<uint8_t>&&, BoolCallback&&, ExceptionCallback&&, ScriptExecutionContext&, WorkQueue&) final;

    // A private key from its seed: a DataError for a seed of the wrong size.
    void importPrivateKey(Vector<uint8_t>&& seed, std::optional<std::span<const uint8_t>> expectedPublicKey, bool extractable, CryptoKeyUsageBitmap, KeyCallback&, ExceptionCallback&);

    Identifier m_identifier;
};

void AKPAlgorithm::generateKey(const CryptoAlgorithmParameters&, bool extractable, CryptoKeyUsageBitmap usages, KeyOrKeyPairCallback&& callback, ExceptionCallback&& exceptionCallback, ScriptExecutionContext&)
{
    auto publicUsages = CryptoKeyAKP::publicUsages(m_identifier);
    auto privateUsages = CryptoKeyAKP::privateUsages(m_identifier);
    if ((usages & ~(publicUsages | privateUsages)) || !(usages & privateUsages)) {
        exceptionCallback(ExceptionCode::SyntaxError);
        return;
    }
    Vector<uint8_t> seed(seedSize(m_identifier));
    cryptographicallyRandomValues(seed.mutableSpan());
    auto publicKey = publicKeyFromSeed(m_identifier, seed.span());
    auto publicCryptoKey = CryptoKeyAKP::create(m_identifier, CryptoKeyType::Public, Vector<uint8_t> { publicKey }, { }, true, usages & publicUsages);
    auto privateCryptoKey = CryptoKeyAKP::create(m_identifier, CryptoKeyType::Private, WTF::move(publicKey), WTF::move(seed), extractable, usages & privateUsages);
    callback(CryptoKeyPair { WTF::move(publicCryptoKey), WTF::move(privateCryptoKey) });
}

void AKPAlgorithm::importPrivateKey(Vector<uint8_t>&& seed, std::optional<std::span<const uint8_t>> expectedPublicKey, bool extractable, CryptoKeyUsageBitmap usages, KeyCallback& callback, ExceptionCallback& exceptionCallback)
{
    if (seed.size() != seedSize(m_identifier)) {
        exceptionCallback(ExceptionCode::DataError);
        return;
    }
    auto publicKey = publicKeyFromSeed(m_identifier, seed.span());
    if (expectedPublicKey && !std::ranges::equal(publicKey, *expectedPublicKey)) {
        exceptionCallback(ExceptionCode::DataError);
        return;
    }
    callback(CryptoKeyAKP::create(m_identifier, CryptoKeyType::Private, WTF::move(publicKey), WTF::move(seed), extractable, usages));
}

void AKPAlgorithm::importSeed(Vector<uint8_t>&& seed, bool extractable, CryptoKeyUsageBitmap usages, KeyCallback&& callback, ExceptionCallback&& exceptionCallback)
{
    if (usages & ~CryptoKeyAKP::privateUsages(m_identifier)) {
        exceptionCallback(ExceptionCode::SyntaxError);
        return;
    }
    importPrivateKey(WTF::move(seed), std::nullopt, extractable, usages, callback, exceptionCallback);
}

void AKPAlgorithm::importKey(CryptoKeyFormat format, KeyData&& data, const CryptoAlgorithmParameters&, bool extractable, CryptoKeyUsageBitmap usages, KeyCallback&& callback, ExceptionCallback&& exceptionCallback)
{
    // Web Crypto checks a public key's contents as it is used: encapsulate() fails on a bad
    // one, and verify() is false.
    auto importPublicKey = [&](Vector<uint8_t>&& publicKey) {
        if (publicKey.size() != publicKeySize(m_identifier)) {
            exceptionCallback(ExceptionCode::DataError);
            return;
        }
        callback(CryptoKeyAKP::create(m_identifier, CryptoKeyType::Public, WTF::move(publicKey), { }, extractable, usages));
    };
    bool isPrivate = format == CryptoKeyFormat::Pkcs8 || (format == CryptoKeyFormat::Jwk && !std::get<JsonWebKey>(data).priv.isNull());
    if ((format == CryptoKeyFormat::Spki || format == CryptoKeyFormat::Pkcs8) && !CryptoKeyAKP::hasDER(m_identifier)) {
        exceptionCallback(ExceptionCode::NotSupportedError);
        return;
    }
    if (usages & ~(isPrivate ? CryptoKeyAKP::privateUsages(m_identifier) : CryptoKeyAKP::publicUsages(m_identifier))) {
        exceptionCallback(ExceptionCode::SyntaxError);
        return;
    }
    switch (format) {
    case CryptoKeyFormat::Raw:
        importPublicKey(WTF::move(std::get<Vector<uint8_t>>(data)));
        return;
    case CryptoKeyFormat::Spki: {
        auto publicKey = CryptoKeyAKP::publicKeyFromSpki(m_identifier, std::get<Vector<uint8_t>>(data).span());
        if (!publicKey) {
            exceptionCallback(ExceptionCode::DataError);
            return;
        }
        importPublicKey(WTF::move(*publicKey));
        return;
    }
    case CryptoKeyFormat::Pkcs8: {
        auto seed = CryptoKeyAKP::seedFromPkcs8(m_identifier, std::get<Vector<uint8_t>>(data).span());
        if (!seed) {
            exceptionCallback(seed.error());
            return;
        }
        importPrivateKey(WTF::move(*seed), std::nullopt, extractable, usages, callback, exceptionCallback);
        return;
    }
    case CryptoKeyFormat::Jwk: {
        auto keys = CryptoKeyAKP::keysFromJwk(m_identifier, std::get<JsonWebKey>(data), extractable, usages);
        if (!keys) {
            exceptionCallback(ExceptionCode::DataError);
            return;
        }
        if (keys->seed)
            importPrivateKey(WTF::move(*keys->seed), keys->publicKey.span(), extractable, usages, callback, exceptionCallback);
        else
            importPublicKey(WTF::move(keys->publicKey));
        return;
    }
    }
    exceptionCallback(ExceptionCode::NotSupportedError);
}

void AKPAlgorithm::exportKey(CryptoKeyFormat format, Ref<CryptoKey>&& key, KeyDataCallback&& callback, ExceptionCallback&& exceptionCallback)
{
    auto& akpKey = downcast<CryptoKeyAKP>(key.get());
    bool isPublic = key->type() == CryptoKeyType::Public;
    switch (format) {
    case CryptoKeyFormat::Raw:
        if (!isPublic)
            break;
        callback(format, Vector<uint8_t> { akpKey.publicKey() });
        return;
    case CryptoKeyFormat::Spki:
    case CryptoKeyFormat::Pkcs8:
        if (!CryptoKeyAKP::hasDER(m_identifier)) {
            exceptionCallback(ExceptionCode::NotSupportedError);
            return;
        }
        if (isPublic != (format == CryptoKeyFormat::Spki))
            break;
        callback(format, isPublic ? akpKey.exportSpki() : akpKey.exportPkcs8());
        return;
    case CryptoKeyFormat::Jwk:
        callback(format, akpKey.exportJwk());
        return;
    }
    exceptionCallback(ExceptionCode::InvalidAccessError);
}

void AKPAlgorithm::encapsulate(Ref<CryptoKey>&& key, VectorCallback&& callback, ExceptionCallback&& exceptionCallback, ScriptExecutionContext& context, WorkQueue& workQueue)
{
    if (key->type() != CryptoKeyType::Public) {
        exceptionCallback(ExceptionCode::InvalidAccessError);
        return;
    }
    dispatchOperationInWorkQueue(workQueue, context, WTF::move(callback), WTF::move(exceptionCallback), [identifier = m_identifier, publicKey = Vector<uint8_t> { downcast<CryptoKeyAKP>(key.get()).publicKey() }]() -> ExceptionOr<Vector<uint8_t>> {
        // The shared secret, then the ciphertext.
        Vector<uint8_t> result(sharedSecretSize + ciphertextSize(identifier));
        auto sharedSecret = result.mutableSpan().first<sharedSecretSize>();
        auto ciphertext = result.mutableSpan().subspan(sharedSecretSize);
        bool encapsulated;
        if (isMLKEM(identifier)) {
            std::array<uint8_t, MLKEM::randomnessSize> randomness;
            cryptographicallyRandomValues(randomness);
            encapsulated = MLKEM::encapsulate(mlkemParameters(identifier), ciphertext, sharedSecret, publicKey.span(), randomness);
        } else {
            Vector<uint8_t> randomness(HybridKEM::randomnessSize(hybridKind(identifier)));
            cryptographicallyRandomValues(randomness.mutableSpan());
            encapsulated = HybridKEM::encapsulate(hybridKind(identifier), ciphertext, sharedSecret, publicKey.span(), randomness.span());
        }
        if (!encapsulated)
            return Exception { ExceptionCode::OperationError };
        return result;
    });
}

void AKPAlgorithm::decapsulate(Ref<CryptoKey>&& key, Vector<uint8_t>&& ciphertext, VectorCallback&& callback, ExceptionCallback&& exceptionCallback, ScriptExecutionContext& context, WorkQueue& workQueue)
{
    if (key->type() != CryptoKeyType::Private) {
        exceptionCallback(ExceptionCode::InvalidAccessError);
        return;
    }
    dispatchOperationInWorkQueue(workQueue, context, WTF::move(callback), WTF::move(exceptionCallback), [identifier = m_identifier, seed = Vector<uint8_t> { downcast<CryptoKeyAKP>(key.get()).seed() }, ciphertext = WTF::move(ciphertext)]() -> ExceptionOr<Vector<uint8_t>> {
        Vector<uint8_t> sharedSecret(sharedSecretSize);
        auto secret = sharedSecret.mutableSpan().first<sharedSecretSize>();
        bool decapsulated = isMLKEM(identifier)
            ? MLKEM::decapsulate(mlkemParameters(identifier), secret, seed.span().first<MLKEM::seedSize>(), ciphertext.span())
            : HybridKEM::decapsulate(hybridKind(identifier), secret, seed.span().first<HybridKEM::seedSize>(), ciphertext.span());
        if (!decapsulated)
            return Exception { ExceptionCode::OperationError };
        return sharedSecret;
    });
}

void AKPAlgorithm::sign(const CryptoAlgorithmParameters& parameters, Ref<CryptoKey>&& key, Vector<uint8_t>&& message, VectorCallback&& callback, ExceptionCallback&& exceptionCallback, ScriptExecutionContext& context, WorkQueue& workQueue)
{
    if (!isMLDSA(m_identifier)) {
        exceptionCallback(ExceptionCode::NotSupportedError);
        return;
    }
    if (key->type() != CryptoKeyType::Private) {
        exceptionCallback(ExceptionCode::InvalidAccessError);
        return;
    }
    auto signingContext = downcast<CryptoAlgorithmContextParams>(parameters).context;
    if (signingContext.size() > 255) {
        exceptionCallback(ExceptionCode::OperationError);
        return;
    }
    dispatchOperationInWorkQueue(workQueue, context, WTF::move(callback), WTF::move(exceptionCallback), [identifier = m_identifier, seed = Vector<uint8_t> { downcast<CryptoKeyAKP>(key.get()).seed() }, message = WTF::move(message), signingContext = WTF::move(signingContext)]() -> ExceptionOr<Vector<uint8_t>> {
        auto parameters = mldsaParameters(identifier);
        Vector<uint8_t> signature(MLDSA::signatureSize(parameters));
        std::array<uint8_t, MLDSA::randomnessSize> randomness;
        cryptographicallyRandomValues(randomness);
        MLDSA::sign(parameters, signature.mutableSpan(), seed.span().first<MLDSA::seedSize>(), message.span(), signingContext.span(), randomness);
        return signature;
    });
}

void AKPAlgorithm::doVerify(const CryptoAlgorithmParameters& parameters, Ref<CryptoKey>&& key, Vector<uint8_t>&& signature, Vector<uint8_t>&& message, BoolCallback&& callback, ExceptionCallback&& exceptionCallback, ScriptExecutionContext& context, WorkQueue& workQueue)
{
    if (!isMLDSA(m_identifier)) {
        exceptionCallback(ExceptionCode::NotSupportedError);
        return;
    }
    if (key->type() != CryptoKeyType::Public) {
        exceptionCallback(ExceptionCode::InvalidAccessError);
        return;
    }
    auto signingContext = downcast<CryptoAlgorithmContextParams>(parameters).context;
    if (signingContext.size() > 255) {
        exceptionCallback(ExceptionCode::OperationError);
        return;
    }
    dispatchOperationInWorkQueue(workQueue, context, WTF::move(callback), WTF::move(exceptionCallback), [identifier = m_identifier, publicKey = Vector<uint8_t> { downcast<CryptoKeyAKP>(key.get()).publicKey() }, signature = WTF::move(signature), message = WTF::move(message), signingContext = WTF::move(signingContext)]() -> ExceptionOr<bool> {
        return MLDSA::verify(mldsaParameters(identifier), signature.span(), publicKey.span(), message.span(), signingContext.span());
    });
}

} // namespace

Ref<CryptoAlgorithm> createPostQuantumAlgorithm(CryptoAlgorithmIdentifier identifier)
{
    return adoptRef(*new AKPAlgorithm(identifier));
}

} // namespace WebCore
