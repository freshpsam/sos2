#include "config.h"
#include "CryptoAlgorithmsSOS2.h"

#include "AesOcbSOS2.h"
#include "Argon2SOS2.h"
#include "CryptoAlgorithm.h"
#include "CryptoAlgorithmAesGcmParams.h"
#include "CryptoAlgorithmAesKeyParams.h"
#include "CryptoAlgorithmEd25519.h"
#include "CryptoAlgorithmModernParams.h"
#include "CryptoAlgorithmX25519.h"
#include "CryptoKeyAES.h"
#include "CryptoKeyRaw.h"
#include "CryptoUtilitiesSOS2.h"
#include "ExceptionOr.h"
#include "KeccakSOS2.h"
#include "ScriptExecutionContext.h"
#include <mbedtls/chachapoly.h>
#include <wtf/CryptographicUtilities.h>
#include <wtf/CryptographicallyRandomNumber.h>

namespace WebCore {

namespace {

using Identifier = CryptoAlgorithmIdentifier;

// The secret keys here are CryptoKeyAES's (AES-OCB, ChaCha20-Poly1305 and KMAC)
// and CryptoKeyRaw's (Argon2's passwords).
static bool hasUsagesOtherThan(CryptoKeyUsageBitmap usages, CryptoKeyUsageBitmap allowed)
{
    return usages & ~allowed;
}

static void exportSecretKey(CryptoKeyFormat format, const CryptoKeyAES& key, String&& alg, CryptoAlgorithm::KeyDataCallback&& callback, CryptoAlgorithm::ExceptionCallback&& exceptionCallback)
{
    switch (format) {
    case CryptoKeyFormat::Raw:
        callback(format, Vector<uint8_t>(key.key()));
        return;
    case CryptoKeyFormat::Jwk: {
        auto jwk = key.exportJwk();
        jwk.alg = WTF::move(alg);
        callback(format, WTF::move(jwk));
        return;
    }
    default:
        exceptionCallback(ExceptionCode::NotSupportedError);
    }
}

// MARK: - SHA-3, cSHAKE, TurboSHAKE and KangarooTwelve

class KeccakDigest final : public CryptoAlgorithm {
public:
    explicit KeccakDigest(Identifier identifier)
        : m_identifier(identifier)
    {
    }

private:
    Identifier identifier() const final { return m_identifier; }
    void digestWithParameters(const CryptoAlgorithmParameters&, Vector<uint8_t>&&, VectorCallback&&, ExceptionCallback&&, ScriptExecutionContext&, WorkQueue&) final;

    Identifier m_identifier;
};

void KeccakDigest::digestWithParameters(const CryptoAlgorithmParameters& parameters, Vector<uint8_t>&& message, VectorCallback&& callback, ExceptionCallback&& exceptionCallback, ScriptExecutionContext& context, WorkQueue& workQueue)
{
    if (auto error = digestParametersError(parameters)) {
        exceptionCallback(*error);
        return;
    }
    auto* cshake = dynamicDowncast<CryptoAlgorithmCShakeParams>(parameters);
    auto* turboShake = dynamicDowncast<CryptoAlgorithmTurboShakeParams>(parameters);
    size_t outputLength = cshake ? cshake->outputLength : turboShake ? turboShake->outputLength
        : m_identifier == Identifier::SHA3_256 ? 256 : m_identifier == Identifier::SHA3_384 ? 384 : 512;
    dispatchOperationInWorkQueue(workQueue, context, WTF::move(callback), WTF::move(exceptionCallback),
        [identifier = m_identifier, size = outputLength / 8, functionName = cshake ? cshake->functionName : Vector<uint8_t> { }, customization = cshake ? cshake->customization : Vector<uint8_t> { },
            domainSeparation = turboShake ? turboShake->domainSeparation : uint8_t { 0 }, message = WTF::move(message)]() -> ExceptionOr<Vector<uint8_t>> {
            Vector<uint8_t> digest;
            if (!digest.tryGrow(size))
                return Exception { ExceptionCode::OperationError };
            switch (identifier) {
            case Identifier::cSHAKE128:
            case Identifier::cSHAKE256:
                Keccak::cshake(identifier == Identifier::cSHAKE128 ? 128 : 256, digest.mutableSpan(), message.span(), functionName.span(), customization.span());
                break;
            case Identifier::KT128:
            case Identifier::KT256:
                Keccak::kangarooTwelve(identifier == Identifier::KT128 ? 128 : 256, digest.mutableSpan(), message.span(), customization.span());
                break;
            case Identifier::TurboSHAKE128:
            case Identifier::TurboSHAKE256:
                Keccak::turboShake(identifier == Identifier::TurboSHAKE128 ? 128 : 256, digest.mutableSpan(), message.span(), domainSeparation);
                break;
            default:
                Keccak::sha3(digest.mutableSpan(), { message.span() });
            }
            return digest;
        });
}

// MARK: - KMAC128 and KMAC256

class KMAC final : public CryptoAlgorithm {
public:
    explicit KMAC(Identifier identifier)
        : m_identifier(identifier)
    {
    }

private:
    Identifier identifier() const final { return m_identifier; }
    unsigned securityBits() const { return m_identifier == Identifier::KMAC128 ? 128 : 256; }
    ASCIILiteral jwkAlg() const { return m_identifier == Identifier::KMAC128 ? "K128"_s : "K256"_s; }

    void sign(const CryptoAlgorithmParameters&, Ref<CryptoKey>&&, Vector<uint8_t>&&, VectorCallback&&, ExceptionCallback&&, ScriptExecutionContext&, WorkQueue&) final;
    void doVerify(const CryptoAlgorithmParameters&, Ref<CryptoKey>&&, Vector<uint8_t>&& signature, Vector<uint8_t>&&, BoolCallback&&, ExceptionCallback&&, ScriptExecutionContext&, WorkQueue&) final;
    void generateKey(const CryptoAlgorithmParameters&, bool extractable, CryptoKeyUsageBitmap, KeyOrKeyPairCallback&&, ExceptionCallback&&, ScriptExecutionContext&) final;
    void importKey(CryptoKeyFormat, KeyData&&, const CryptoAlgorithmParameters&, bool extractable, CryptoKeyUsageBitmap, KeyCallback&&, ExceptionCallback&&) final;
    void exportKey(CryptoKeyFormat, Ref<CryptoKey>&&, KeyDataCallback&&, ExceptionCallback&&) final;
    ExceptionOr<std::optional<size_t>> getKeyLength(const CryptoAlgorithmParameters&) final;

    // The MAC, or a NotSupportedError for an output length SOS2 does not keep in whole bytes.
    ExceptionOr<Function<ExceptionOr<Vector<uint8_t>>()>> mac(const CryptoAlgorithmParameters&, Ref<CryptoKey>&&, Vector<uint8_t>&&);

    Identifier m_identifier;
};

ExceptionOr<Function<ExceptionOr<Vector<uint8_t>>()>> KMAC::mac(const CryptoAlgorithmParameters& parameters, Ref<CryptoKey>&& key, Vector<uint8_t>&& data)
{
    auto& kmacParameters = downcast<CryptoAlgorithmCShakeParams>(parameters);
    if (kmacParameters.outputLength % 8)
        return Exception { ExceptionCode::NotSupportedError };
    return Function<ExceptionOr<Vector<uint8_t>>()> { [securityBits = securityBits(), size = kmacParameters.outputLength / 8, customization = kmacParameters.customization, key = WTF::move(key), data = WTF::move(data)]() -> ExceptionOr<Vector<uint8_t>> {
        Vector<uint8_t> result;
        if (!result.tryGrow(size))
            return Exception { ExceptionCode::OperationError };
        Keccak::kmac(securityBits, result.mutableSpan(), downcast<CryptoKeyAES>(key.get()).key().span(), data.span(), customization.span());
        return result;
    } };
}

void KMAC::sign(const CryptoAlgorithmParameters& parameters, Ref<CryptoKey>&& key, Vector<uint8_t>&& data, VectorCallback&& callback, ExceptionCallback&& exceptionCallback, ScriptExecutionContext& context, WorkQueue& workQueue)
{
    auto mac = this->mac(parameters, WTF::move(key), WTF::move(data));
    if (mac.hasException()) {
        exceptionCallback(mac.releaseException().code());
        return;
    }
    dispatchOperationInWorkQueue(workQueue, context, WTF::move(callback), WTF::move(exceptionCallback), [mac = mac.releaseReturnValue()]() -> ExceptionOr<Vector<uint8_t>> {
        return mac();
    });
}

void KMAC::doVerify(const CryptoAlgorithmParameters& parameters, Ref<CryptoKey>&& key, Vector<uint8_t>&& signature, Vector<uint8_t>&& data, BoolCallback&& callback, ExceptionCallback&& exceptionCallback, ScriptExecutionContext& context, WorkQueue& workQueue)
{
    auto mac = this->mac(parameters, WTF::move(key), WTF::move(data));
    if (mac.hasException()) {
        exceptionCallback(mac.releaseException().code());
        return;
    }
    dispatchOperationInWorkQueue(workQueue, context, WTF::move(callback), WTF::move(exceptionCallback), [mac = mac.releaseReturnValue(), signature = WTF::move(signature)]() -> ExceptionOr<bool> {
        auto expected = mac();
        if (expected.hasException())
            return expected.releaseException();
        auto tag = expected.releaseReturnValue();
        return tag.size() == signature.size() && !constantTimeMemcmp(tag.span(), signature.span());
    });
}

void KMAC::generateKey(const CryptoAlgorithmParameters& parameters, bool extractable, CryptoKeyUsageBitmap usages, KeyOrKeyPairCallback&& callback, ExceptionCallback&& exceptionCallback, ScriptExecutionContext&)
{
    if (hasUsagesOtherThan(usages, CryptoKeyUsageSign | CryptoKeyUsageVerify)) {
        exceptionCallback(ExceptionCode::SyntaxError);
        return;
    }
    auto length = downcast<CryptoAlgorithmKmacKeyParams>(parameters).length.value_or(securityBits());
    if (!length) {
        exceptionCallback(ExceptionCode::OperationError);
        return;
    }
    // SOS2 keeps KMAC keys in whole bytes and caps generated keys so CryptoKeyAES::create cannot OOM.
    if (length % 8) {
        exceptionCallback(ExceptionCode::NotSupportedError);
        return;
    }
    if (length / 8 > 1024 * 1024) {
        exceptionCallback(ExceptionCode::OperationError);
        return;
    }
    Vector<uint8_t> keyData;
    if (!keyData.tryGrow(length / 8)) {
        exceptionCallback(ExceptionCode::OperationError);
        return;
    }
    cryptographicallyRandomValues(keyData.mutableSpan());
    callback(CryptoKeyAES::create(m_identifier, keyData, extractable, usages));
}

void KMAC::importKey(CryptoKeyFormat format, KeyData&& data, const CryptoAlgorithmParameters& parameters, bool extractable, CryptoKeyUsageBitmap usages, KeyCallback&& callback, ExceptionCallback&& exceptionCallback)
{
    if (hasUsagesOtherThan(usages, CryptoKeyUsageSign | CryptoKeyUsageVerify)) {
        exceptionCallback(ExceptionCode::SyntaxError);
        return;
    }
    RefPtr<CryptoKeyAES> key;
    switch (format) {
    case CryptoKeyFormat::Raw:
        key = CryptoKeyAES::create(m_identifier, std::get<Vector<uint8_t>>(data), extractable, usages);
        break;
    case CryptoKeyFormat::Jwk:
        key = CryptoKeyAES::importJwk(m_identifier, WTF::move(std::get<JsonWebKey>(data)), extractable, usages, [alg = jwkAlg()](size_t, const String& keyAlg) {
            return keyAlg.isNull() || keyAlg == alg;
        });
        break;
    default:
        exceptionCallback(ExceptionCode::NotSupportedError);
        return;
    }
    if (!key || key->key().isEmpty() || key->key().size() > SIZE_MAX / 8) {
        exceptionCallback(ExceptionCode::DataError);
        return;
    }
    // A length names the key's bits: more than its last byte holds, or fewer, is an error.
    size_t keyBits = key->key().size() * 8;
    if (auto length = downcast<CryptoAlgorithmKmacKeyParams>(parameters).length) {
        if (*length > keyBits || *length <= keyBits - 8) {
            exceptionCallback(ExceptionCode::DataError);
            return;
        }
        if (*length != keyBits) {
            exceptionCallback(ExceptionCode::NotSupportedError);
            return;
        }
    }
    callback(*key);
}

void KMAC::exportKey(CryptoKeyFormat format, Ref<CryptoKey>&& key, KeyDataCallback&& callback, ExceptionCallback&& exceptionCallback)
{
    exportSecretKey(format, downcast<CryptoKeyAES>(key.get()), jwkAlg(), WTF::move(callback), WTF::move(exceptionCallback));
}

ExceptionOr<std::optional<size_t>> KMAC::getKeyLength(const CryptoAlgorithmParameters& parameters)
{
    auto length = downcast<CryptoAlgorithmKmacKeyParams>(parameters).length.value_or(securityBits());
    if (!length)
        return Exception { ExceptionCode::TypeError };
    return std::optional<size_t> { length };
}

// MARK: - AES-OCB and ChaCha20-Poly1305

class AEAD final : public CryptoAlgorithm {
public:
    explicit AEAD(Identifier identifier)
        : m_identifier(identifier)
    {
    }

private:
    Identifier identifier() const final { return m_identifier; }
    bool isChaCha() const { return m_identifier == Identifier::ChaCha20_Poly1305; }

    void encrypt(const CryptoAlgorithmParameters&, Ref<CryptoKey>&&, Vector<uint8_t>&&, VectorCallback&&, ExceptionCallback&&, ScriptExecutionContext&, WorkQueue&) final;
    void decrypt(const CryptoAlgorithmParameters&, Ref<CryptoKey>&&, Vector<uint8_t>&&, VectorCallback&&, ExceptionCallback&&, ScriptExecutionContext&, WorkQueue&) final;
    void generateKey(const CryptoAlgorithmParameters&, bool extractable, CryptoKeyUsageBitmap, KeyOrKeyPairCallback&&, ExceptionCallback&&, ScriptExecutionContext&) final;
    void importKey(CryptoKeyFormat, KeyData&&, const CryptoAlgorithmParameters&, bool extractable, CryptoKeyUsageBitmap, KeyCallback&&, ExceptionCallback&&) final;
    void exportKey(CryptoKeyFormat, Ref<CryptoKey>&&, KeyDataCallback&&, ExceptionCallback&&) final;
    ExceptionOr<std::optional<size_t>> getKeyLength(const CryptoAlgorithmParameters&) final;

    String jwkAlg(size_t keySize) const;
    void run(bool encrypt, const CryptoAlgorithmParameters&, Ref<CryptoKey>&&, Vector<uint8_t>&&, VectorCallback&&, ExceptionCallback&&, ScriptExecutionContext&, WorkQueue&);

    Identifier m_identifier;
};

static constexpr auto aeadUsages = CryptoKeyUsageEncrypt | CryptoKeyUsageDecrypt | CryptoKeyUsageWrapKey | CryptoKeyUsageUnwrapKey;

String AEAD::jwkAlg(size_t keySize) const
{
    if (isChaCha())
        return "C20P"_s;
    return makeString('A', keySize * 8, "OCB"_s);
}

static bool chachaPoly(bool encrypt, std::span<uint8_t> output, std::span<const uint8_t> key, std::span<const uint8_t> nonce, std::span<const uint8_t> associatedData, std::span<const uint8_t> input)
{
    CryptoSOS2::Scoped<mbedtls_chachapoly_context, mbedtls_chachapoly_init, mbedtls_chachapoly_free> context;
    if (mbedtls_chachapoly_setkey(&context.value, key.data()))
        return false;
    if (encrypt)
        return !mbedtls_chachapoly_encrypt_and_tag(&context.value, input.size(), nonce.data(), associatedData.data(), associatedData.size(), input.data(), output.data(), output.subspan(input.size()).data());
    return !mbedtls_chachapoly_auth_decrypt(&context.value, output.size(), nonce.data(), associatedData.data(), associatedData.size(), input.subspan(output.size()).data(), input.data(), output.data());
}

void AEAD::run(bool encrypt, const CryptoAlgorithmParameters& parameters, Ref<CryptoKey>&& key, Vector<uint8_t>&& input, VectorCallback&& callback, ExceptionCallback&& exceptionCallback, ScriptExecutionContext& context, WorkQueue& workQueue)
{
    auto& aeadParameters = downcast<CryptoAlgorithmAesGcmParams>(parameters);
    auto tagSize = aeadTagSize(aeadParameters);
    if (!tagSize || (!encrypt && input.size() < tagSize)) {
        exceptionCallback(ExceptionCode::OperationError);
        return;
    }
    dispatchOperationInWorkQueue(workQueue, context, WTF::move(callback), WTF::move(exceptionCallback),
        [encrypt, isChaCha = isChaCha(), tagSize, nonce = aeadParameters.ivVector(), associatedData = aeadParameters.additionalDataVector(), key = WTF::move(key), input = WTF::move(input)]() -> ExceptionOr<Vector<uint8_t>> {
            auto keyData = downcast<CryptoKeyAES>(key.get()).key().span();
            Vector<uint8_t> output(encrypt ? input.size() + tagSize : input.size() - tagSize);
            bool succeeded = isChaCha ? chachaPoly(encrypt, output.mutableSpan(), keyData, nonce.span(), associatedData.span(), input.span())
                : encrypt ? AESOCB::encrypt(output.mutableSpan(), keyData, nonce.span(), associatedData.span(), input.span(), tagSize)
                : AESOCB::decrypt(output.mutableSpan(), keyData, nonce.span(), associatedData.span(), input.span(), tagSize);
            if (!succeeded)
                return Exception { ExceptionCode::OperationError };
            return output;
        });
}

void AEAD::encrypt(const CryptoAlgorithmParameters& parameters, Ref<CryptoKey>&& key, Vector<uint8_t>&& plainText, VectorCallback&& callback, ExceptionCallback&& exceptionCallback, ScriptExecutionContext& context, WorkQueue& workQueue)
{
    run(true, parameters, WTF::move(key), WTF::move(plainText), WTF::move(callback), WTF::move(exceptionCallback), context, workQueue);
}

void AEAD::decrypt(const CryptoAlgorithmParameters& parameters, Ref<CryptoKey>&& key, Vector<uint8_t>&& cipherText, VectorCallback&& callback, ExceptionCallback&& exceptionCallback, ScriptExecutionContext& context, WorkQueue& workQueue)
{
    run(false, parameters, WTF::move(key), WTF::move(cipherText), WTF::move(callback), WTF::move(exceptionCallback), context, workQueue);
}

void AEAD::generateKey(const CryptoAlgorithmParameters& parameters, bool extractable, CryptoKeyUsageBitmap usages, KeyOrKeyPairCallback&& callback, ExceptionCallback&& exceptionCallback, ScriptExecutionContext&)
{
    if (hasUsagesOtherThan(usages, aeadUsages)) {
        exceptionCallback(ExceptionCode::SyntaxError);
        return;
    }
    RefPtr<CryptoKeyAES> key;
    if (isChaCha()) {
        Vector<uint8_t> keyData(32);
        cryptographicallyRandomValues(keyData.mutableSpan());
        key = CryptoKeyAES::create(m_identifier, keyData, extractable, usages);
    } else
        key = CryptoKeyAES::generate(m_identifier, downcast<CryptoAlgorithmAesKeyParams>(parameters).length, extractable, usages);
    if (!key) {
        exceptionCallback(ExceptionCode::OperationError);
        return;
    }
    callback(key.releaseNonNull());
}

void AEAD::importKey(CryptoKeyFormat format, KeyData&& data, const CryptoAlgorithmParameters&, bool extractable, CryptoKeyUsageBitmap usages, KeyCallback&& callback, ExceptionCallback&& exceptionCallback)
{
    if (hasUsagesOtherThan(usages, aeadUsages)) {
        exceptionCallback(ExceptionCode::SyntaxError);
        return;
    }
    RefPtr<CryptoKeyAES> key;
    switch (format) {
    case CryptoKeyFormat::Raw:
        key = CryptoKeyAES::importRaw(m_identifier, WTF::move(std::get<Vector<uint8_t>>(data)), extractable, usages);
        break;
    case CryptoKeyFormat::Jwk:
        key = CryptoKeyAES::importJwk(m_identifier, WTF::move(std::get<JsonWebKey>(data)), extractable, usages, [this](size_t lengthInBits, const String& alg) {
            bool validLength = isChaCha() ? lengthInBits == 256 : (lengthInBits == 128 || lengthInBits == 192 || lengthInBits == 256);
            return validLength && (alg.isNull() || alg == jwkAlg(lengthInBits / 8));
        });
        break;
    default:
        exceptionCallback(ExceptionCode::NotSupportedError);
        return;
    }
    if (!key || (isChaCha() && key->key().size() != 32)) {
        exceptionCallback(ExceptionCode::DataError);
        return;
    }
    callback(*key);
}

void AEAD::exportKey(CryptoKeyFormat format, Ref<CryptoKey>&& key, KeyDataCallback&& callback, ExceptionCallback&& exceptionCallback)
{
    auto& aesKey = downcast<CryptoKeyAES>(key.get());
    exportSecretKey(format, aesKey, jwkAlg(aesKey.key().size()), WTF::move(callback), WTF::move(exceptionCallback));
}

ExceptionOr<std::optional<size_t>> AEAD::getKeyLength(const CryptoAlgorithmParameters& parameters)
{
    if (isChaCha())
        return std::optional<size_t> { 256 };
    return CryptoKeyAES::getKeyLength(parameters);
}

// MARK: - Argon2d, Argon2i and Argon2id

class Argon2KDF final : public CryptoAlgorithm {
public:
    explicit Argon2KDF(Identifier identifier)
        : m_identifier(identifier)
    {
    }

private:
    Identifier identifier() const final { return m_identifier; }

    void deriveBits(const CryptoAlgorithmParameters&, Ref<CryptoKey>&&, std::optional<size_t> length, VectorCallback&&, ExceptionCallback&&, ScriptExecutionContext&, WorkQueue&) final;
    void importKey(CryptoKeyFormat, KeyData&&, const CryptoAlgorithmParameters&, bool extractable, CryptoKeyUsageBitmap, KeyCallback&&, ExceptionCallback&&) final;
    ExceptionOr<std::optional<size_t>> getKeyLength(const CryptoAlgorithmParameters&) final { return std::optional<size_t> { }; }

    Identifier m_identifier;
};

void Argon2KDF::deriveBits(const CryptoAlgorithmParameters& parameters, Ref<CryptoKey>&& key, std::optional<size_t> length, VectorCallback&& callback, ExceptionCallback&& exceptionCallback, ScriptExecutionContext& context, WorkQueue& workQueue)
{
    auto& argon2Parameters = downcast<CryptoAlgorithmArgon2Params>(parameters);
    if (!argon2Parameters.areValid(length)) {
        exceptionCallback(ExceptionCode::OperationError);
        return;
    }
    auto variant = m_identifier == Identifier::Argon2d ? Argon2::Variant::Argon2d : m_identifier == Identifier::Argon2i ? Argon2::Variant::Argon2i : Argon2::Variant::Argon2id;
    dispatchOperationInWorkQueue(workQueue, context, WTF::move(callback), WTF::move(exceptionCallback),
        [variant, size = *length / 8, nonce = argon2Parameters.nonce, secretValue = argon2Parameters.secretValue, associatedData = argon2Parameters.associatedData,
            parallelism = argon2Parameters.parallelism, memory = argon2Parameters.memory, passes = argon2Parameters.passes, key = WTF::move(key)]() -> ExceptionOr<Vector<uint8_t>> {
            Vector<uint8_t> tag;
            if (!tag.tryGrow(size) || !Argon2::derive(tag.mutableSpan(), variant, downcast<CryptoKeyRaw>(key.get()).key().span(), nonce.span(), secretValue.span(), associatedData.span(), parallelism, memory, passes))
                return Exception { ExceptionCode::OperationError };
            return tag;
        });
}

void Argon2KDF::importKey(CryptoKeyFormat format, KeyData&& data, const CryptoAlgorithmParameters&, bool extractable, CryptoKeyUsageBitmap usages, KeyCallback&& callback, ExceptionCallback&& exceptionCallback)
{
    if (format != CryptoKeyFormat::Raw) {
        exceptionCallback(ExceptionCode::NotSupportedError);
        return;
    }
    if (hasUsagesOtherThan(usages, CryptoKeyUsageDeriveKey | CryptoKeyUsageDeriveBits) || extractable) {
        exceptionCallback(ExceptionCode::SyntaxError);
        return;
    }
    callback(CryptoKeyRaw::create(m_identifier, WTF::move(std::get<Vector<uint8_t>>(data)), usages));
}

template<typename AlgorithmClass, Identifier identifier>
Ref<CryptoAlgorithm> create()
{
    return adoptRef(*new AlgorithmClass(identifier));
}

} // namespace

std::span<const ModernCryptoAlgorithm> modernCryptoAlgorithms()
{
    static constexpr ModernCryptoAlgorithm algorithms[] = {
        { "AES-OCB"_s, Identifier::AES_OCB, create<AEAD, Identifier::AES_OCB> },
        { "ChaCha20-Poly1305"_s, Identifier::ChaCha20_Poly1305, create<AEAD, Identifier::ChaCha20_Poly1305> },
        { "KMAC128"_s, Identifier::KMAC128, create<KMAC, Identifier::KMAC128> },
        { "KMAC256"_s, Identifier::KMAC256, create<KMAC, Identifier::KMAC256> },
        { "SHA3-256"_s, Identifier::SHA3_256, create<KeccakDigest, Identifier::SHA3_256> },
        { "SHA3-384"_s, Identifier::SHA3_384, create<KeccakDigest, Identifier::SHA3_384> },
        { "SHA3-512"_s, Identifier::SHA3_512, create<KeccakDigest, Identifier::SHA3_512> },
        { "cSHAKE128"_s, Identifier::cSHAKE128, create<KeccakDigest, Identifier::cSHAKE128> },
        { "cSHAKE256"_s, Identifier::cSHAKE256, create<KeccakDigest, Identifier::cSHAKE256> },
        { "TurboSHAKE128"_s, Identifier::TurboSHAKE128, create<KeccakDigest, Identifier::TurboSHAKE128> },
        { "TurboSHAKE256"_s, Identifier::TurboSHAKE256, create<KeccakDigest, Identifier::TurboSHAKE256> },
        { "KT128"_s, Identifier::KT128, create<KeccakDigest, Identifier::KT128> },
        { "KT256"_s, Identifier::KT256, create<KeccakDigest, Identifier::KT256> },
        { "Argon2d"_s, Identifier::Argon2d, create<Argon2KDF, Identifier::Argon2d> },
        { "Argon2i"_s, Identifier::Argon2i, create<Argon2KDF, Identifier::Argon2i> },
        { "Argon2id"_s, Identifier::Argon2id, create<Argon2KDF, Identifier::Argon2id> },
        { "Ed448"_s, Identifier::Ed448, CryptoAlgorithmEd25519::createEd448 },
        { "X448"_s, Identifier::X448, CryptoAlgorithmX25519::createX448 },
        { "ML-KEM-512"_s, Identifier::ML_KEM_512, createPostQuantumAlgorithm<Identifier::ML_KEM_512> },
        { "ML-KEM-768"_s, Identifier::ML_KEM_768, createPostQuantumAlgorithm<Identifier::ML_KEM_768> },
        { "ML-KEM-1024"_s, Identifier::ML_KEM_1024, createPostQuantumAlgorithm<Identifier::ML_KEM_1024> },
        { "ML-DSA-44"_s, Identifier::ML_DSA_44, createPostQuantumAlgorithm<Identifier::ML_DSA_44> },
        { "ML-DSA-65"_s, Identifier::ML_DSA_65, createPostQuantumAlgorithm<Identifier::ML_DSA_65> },
        { "ML-DSA-87"_s, Identifier::ML_DSA_87, createPostQuantumAlgorithm<Identifier::ML_DSA_87> },
        { "MLKEM768-P256"_s, Identifier::MLKEM768_P256, createPostQuantumAlgorithm<Identifier::MLKEM768_P256> },
        { "MLKEM768-X25519"_s, Identifier::MLKEM768_X25519, createPostQuantumAlgorithm<Identifier::MLKEM768_X25519> },
        { "MLKEM1024-P384"_s, Identifier::MLKEM1024_P384, createPostQuantumAlgorithm<Identifier::MLKEM1024_P384> },
    };
    return algorithms;
}

} // namespace WebCore
