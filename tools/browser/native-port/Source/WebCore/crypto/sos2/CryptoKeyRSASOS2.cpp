#include "config.h"
#include "CryptoKeyRSA.h"

#include "CryptoAlgorithmRSASSA_PKCS1_v1_5.h"
#include "CryptoAlgorithmRSA_OAEP.h"
#include "CryptoAlgorithmRSA_PSS.h"
#include "CryptoAlgorithmRegistry.h"
#include "CryptoAlgorithmRsaOaepParams.h"
#include "CryptoAlgorithmRsaPssParams.h"
#include "CryptoKeyPair.h"
#include "CryptoKeyRSAComponents.h"
#include "CryptoUtilitiesSOS2.h"
#include "ScriptExecutionContext.h"
#include <JavaScriptCore/TypedArrayInlines.h>
#include <bit>
#include <climits>
#include <mbedtls/rsa.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/WorkQueue.h>

namespace WebCore {

using namespace CryptoSOS2;
using RSAContext = Scoped<mbedtls_rsa_context, mbedtls_rsa_init, mbedtls_rsa_free>;

// rsaEncryption with its NULL parameters, the only algorithm Web Crypto's RSA keys take.
static constexpr uint8_t rsaEncryption[] = { 0x30, 0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x01, 0x05, 0x00 };

// Builds an Mbed TLS key from the numbers. Private operations change the
// context's blinding values, so every operation sets up its own.
static bool load(RSAContext& context, const CryptoKeyRSAComponents& key, int padding = MBEDTLS_RSA_PKCS_V15, mbedtls_md_type_t digest = MBEDTLS_MD_NONE)
{
    auto pointer = [](const Vector<uint8_t>& number) {
        return number.span().data();
    };
    auto& p = key.firstPrimeInfo().primeFactor;
    auto& q = key.secondPrimeInfo().primeFactor;
    auto& d = key.privateExponent();
    bool isPrivate = key.type() == CryptoKeyRSAComponents::Type::Private;
    if (key.modulus().isEmpty() || key.exponent().isEmpty() || (isPrivate && (p.isEmpty() || q.isEmpty() || d.isEmpty())))
        return false;
    return !mbedtls_rsa_import_raw(&context.value, pointer(key.modulus()), key.modulus().size(), isPrivate ? pointer(p) : nullptr, p.size(),
        isPrivate ? pointer(q) : nullptr, q.size(), isPrivate ? pointer(d) : nullptr, d.size(), pointer(key.exponent()), key.exponent().size())
        && !mbedtls_rsa_complete(&context.value)
        && !mbedtls_rsa_set_padding(&context.value, padding, digest);
}

// The key's numbers as Mbed TLS works them out, without leading zeros.
static std::unique_ptr<CryptoKeyRSAComponents> components(const mbedtls_rsa_context& context, bool isPrivate)
{
    MPI n, e, d, p, q, dp, dq, qi;
    if (mbedtls_rsa_export(&context, &n.value, isPrivate ? &p.value : nullptr, isPrivate ? &q.value : nullptr, isPrivate ? &d.value : nullptr, &e.value)
        || (isPrivate && mbedtls_rsa_export_crt(&context, &dp.value, &dq.value, &qi.value)))
        return nullptr;
    if (!isPrivate)
        return CryptoKeyRSAComponents::createPublic(bytes(n.value), bytes(e.value));
    return CryptoKeyRSAComponents::createPrivateWithAdditionalData(bytes(n.value), bytes(e.value), bytes(d.value),
        { bytes(p.value), bytes(dp.value), { } }, { bytes(q.value), bytes(dq.value), bytes(qi.value) }, { });
}

static mbedtls_md_type_t digestType(const CryptoKeyRSA& key)
{
    auto* info = digestInfo(key.hashAlgorithmIdentifier());
    return info ? mbedtls_md_get_type(info) : MBEDTLS_MD_NONE;
}

CryptoKeyRSA::CryptoKeyRSA(CryptoAlgorithmIdentifier identifier, CryptoAlgorithmIdentifier hash, bool hasHash, CryptoKeyType type, PlatformRSAKeyContainer&& platformKey, bool extractable, CryptoKeyUsageBitmap usages)
    : CryptoKey(identifier, type, extractable, usages)
    , m_platformKey(WTF::move(platformKey))
    , m_restrictedToSpecificHash(hasHash)
    , m_hash(hash)
{
}

RefPtr<CryptoKeyRSA> CryptoKeyRSA::create(CryptoAlgorithmIdentifier identifier, CryptoAlgorithmIdentifier hash, bool hasHash, const CryptoKeyRSAComponents& keyData, bool extractable, CryptoKeyUsageBitmap usages)
{
    // Like GCrypt and OpenSSL, private keys need their two primes and no more.
    bool isPrivate = keyData.type() == CryptoKeyRSAComponents::Type::Private;
    RSAContext context;
    if ((isPrivate && !keyData.hasAdditionalPrivateKeyParameters()) || !keyData.otherPrimeInfos().isEmpty() || !load(context, keyData)
        || (isPrivate ? mbedtls_rsa_check_privkey(&context.value) : mbedtls_rsa_check_pubkey(&context.value)))
        return nullptr;
    // Mbed TLS works the CRT numbers out itself: given ones that differ make an invalid key.
    auto same = [](const Vector<uint8_t>& given, const Vector<uint8_t>& derived) {
        return equalSpans(withoutLeadingZeros(given.span()), derived.span());
    };
    auto key = components(context.value, isPrivate);
    if (!key || (isPrivate && !(same(keyData.firstPrimeInfo().factorCRTExponent, key->firstPrimeInfo().factorCRTExponent)
        && same(keyData.secondPrimeInfo().factorCRTExponent, key->secondPrimeInfo().factorCRTExponent)
        && same(keyData.secondPrimeInfo().factorCRTCoefficient, key->secondPrimeInfo().factorCRTCoefficient))))
        return nullptr;
    return adoptRef(new CryptoKeyRSA(identifier, hash, hasHash, isPrivate ? CryptoKeyType::Private : CryptoKeyType::Public, WTF::move(key), extractable, usages));
}

bool CryptoKeyRSA::isRestrictedToHash(CryptoAlgorithmIdentifier& identifier) const
{
    if (!m_restrictedToSpecificHash)
        return false;
    identifier = m_hash;
    return true;
}

size_t CryptoKeyRSA::keySizeInBits() const
{
    auto& modulus = m_platformKey->modulus();
    return modulus.size() * 8 - std::countl_zero(modulus[0]);
}

auto CryptoKeyRSA::algorithm() const -> KeyAlgorithm
{
    CryptoRsaKeyAlgorithm algorithm {
        CryptoKeyAlgorithm { CryptoAlgorithmRegistry::singleton().name(algorithmIdentifier()) },
        static_cast<unsigned>(keySizeInBits()),
        Uint8Array::create(m_platformKey->exponent().span())
    };
    if (m_restrictedToSpecificHash)
        return CryptoRsaHashedKeyAlgorithm { WTF::move(algorithm), CryptoKeyAlgorithm { CryptoAlgorithmRegistry::singleton().name(m_hash) } };
    return algorithm;
}

void CryptoKeyRSA::generatePair(CryptoAlgorithmIdentifier algorithm, CryptoAlgorithmIdentifier hash, bool hasHash, unsigned modulusLength, const Vector<uint8_t>& publicExponent, bool extractable, CryptoKeyUsageBitmap usages, KeyPairCallback&& callback, VoidCallback&& failureCallback, ScriptExecutionContext* context)
{
    // Mbed TLS takes an int exponent, and with an even one it would never find primes.
    // Cap modulusLength to prevent stalling the shared WorkQueue for minutes.
    auto exponentBytes = withoutLeadingZeros(publicExponent.span());
    int64_t exponent = 0;
    for (auto byte : exponentBytes.first(std::min<size_t>(exponentBytes.size(), 4)))
        exponent = exponent << 8 | byte;
    if (modulusLength < 128 || modulusLength > 8192 || exponentBytes.size() > 4 || exponent > INT_MAX || exponent < 3 || !(exponent & 1)) {
        failureCallback();
        return;
    }

    // Finding primes takes seconds on a phone: keep it off the page's thread.
    static NeverDestroyed<Ref<WorkQueue>> queue { WorkQueue::create("org.WebKit.CryptoKeyRSA"_s) };
    queue.get()->dispatch([algorithm, hash, hasHash, modulusLength, exponent, extractable, usages, callback = WTF::move(callback), failureCallback = WTF::move(failureCallback), contextIdentifier = context->identifier()] mutable {
        RSAContext rsa;
        std::unique_ptr<CryptoKeyRSAComponents> privateKey;
        std::unique_ptr<CryptoKeyRSAComponents> publicKey;
        if (!mbedtls_rsa_gen_key(&rsa.value, randomBytes, nullptr, modulusLength, static_cast<int>(exponent))) {
            privateKey = components(rsa.value, true);
            publicKey = components(rsa.value, false);
        }
        ScriptExecutionContext::postTaskTo(contextIdentifier, [algorithm, hash, hasHash, extractable, usages, privateKey = WTF::move(privateKey), publicKey = WTF::move(publicKey), callback = WTF::move(callback), failureCallback = WTF::move(failureCallback)](auto&) mutable {
            if (!privateKey || !publicKey) {
                failureCallback();
                return;
            }
            callback(CryptoKeyPair {
                CryptoKeyRSA::create(algorithm, hash, hasHash, CryptoKeyType::Public, WTF::move(publicKey), true, usages),
                CryptoKeyRSA::create(algorithm, hash, hasHash, CryptoKeyType::Private, WTF::move(privateKey), extractable, usages)
            });
        });
    });
}

RefPtr<CryptoKeyRSA> CryptoKeyRSA::importSpki(CryptoAlgorithmIdentifier identifier, std::optional<CryptoAlgorithmIdentifier> hash, Vector<uint8_t>&& keyData, bool extractable, CryptoKeyUsageBitmap usages)
{
    auto info = parseSubjectPublicKeyInfo(keyData.span());
    if (!info || !equalSpans(info->algorithm, std::span { rsaEncryption }.subspan(4, 9)) || (!info->parameters.empty() && !equalSpans(info->parameters, std::span { rsaEncryption }.last(2))))
        return nullptr;
    // RSAPublicKey: the modulus and the exponent.
    DERReader outer(info->key);
    auto sequence = outer.read(0x30);
    if (!sequence || !outer.atEnd())
        return nullptr;
    DERReader reader(*sequence);
    auto n = reader.readUnsigned();
    auto e = reader.readUnsigned();
    if (!n || !e || !reader.atEnd())
        return nullptr;
    auto components = CryptoKeyRSAComponents::createPublic(Vector<uint8_t>(*n), Vector<uint8_t>(*e));
    // SHA_1 only fills the place of a hash the key is not restricted to.
    return create(identifier, hash.value_or(CryptoAlgorithmIdentifier::SHA_1), !!hash, *components, extractable, usages);
}

RefPtr<CryptoKeyRSA> CryptoKeyRSA::importPkcs8(CryptoAlgorithmIdentifier identifier, std::optional<CryptoAlgorithmIdentifier> hash, Vector<uint8_t>&& keyData, bool extractable, CryptoKeyUsageBitmap usages)
{
    auto info = parsePrivateKeyInfo(keyData.span());
    if (!info || !equalSpans(info->algorithm, std::span { rsaEncryption }.subspan(4, 9)) || (!info->parameters.empty() && !equalSpans(info->parameters, std::span { rsaEncryption }.last(2))))
        return nullptr;
    // RSAPrivateKey: version 0 (two primes), then n, e, d, p, q, dp, dq and qi.
    DERReader outer(info->key);
    auto sequence = outer.read(0x30);
    if (!sequence || !outer.atEnd())
        return nullptr;
    DERReader reader(*sequence);
    auto version = reader.read(0x02);
    if (!version || version->size() != 1 || version->front())
        return nullptr;
    Vector<uint8_t> numbers[8];
    for (auto& number : numbers) {
        auto value = reader.readUnsigned();
        if (!value)
            return nullptr;
        number = *value;
    }
    if (!reader.atEnd())
        return nullptr;
    auto components = CryptoKeyRSAComponents::createPrivateWithAdditionalData(WTF::move(numbers[0]), WTF::move(numbers[1]), WTF::move(numbers[2]),
        { WTF::move(numbers[3]), WTF::move(numbers[5]), { } }, { WTF::move(numbers[4]), WTF::move(numbers[6]), WTF::move(numbers[7]) }, { });
    return create(identifier, hash.value_or(CryptoAlgorithmIdentifier::SHA_1), !!hash, *components, extractable, usages);
}

ExceptionOr<Vector<uint8_t>> CryptoKeyRSA::exportSpki() const
{
    if (type() != CryptoKeyType::Public)
        return Exception { ExceptionCode::InvalidAccessError };
    Vector<uint8_t> numbers;
    appendDERInteger(numbers, m_platformKey->modulus().span());
    appendDERInteger(numbers, m_platformKey->exponent().span());
    Vector<uint8_t> key;
    appendDER(key, 0x30, numbers.span());
    return encodeSubjectPublicKeyInfo(std::span { rsaEncryption }, key.span());
}

ExceptionOr<Vector<uint8_t>> CryptoKeyRSA::exportPkcs8() const
{
    if (type() != CryptoKeyType::Private)
        return Exception { ExceptionCode::InvalidAccessError };
    auto& first = m_platformKey->firstPrimeInfo();
    auto& second = m_platformKey->secondPrimeInfo();
    static constexpr uint8_t version[] = { 0x02, 0x01, 0x00 };
    Vector<uint8_t> numbers(std::span { version });
    for (auto* number : { &m_platformKey->modulus(), &m_platformKey->exponent(), &m_platformKey->privateExponent(), &first.primeFactor, &second.primeFactor, &first.factorCRTExponent, &second.factorCRTExponent, &second.factorCRTCoefficient })
        appendDERInteger(numbers, number->span());
    Vector<uint8_t> key;
    appendDER(key, 0x30, numbers.span());
    return encodePrivateKeyInfo(std::span { rsaEncryption }, key.span());
}

std::unique_ptr<CryptoKeyRSAComponents> CryptoKeyRSA::exportData() const
{
    auto& key = *m_platformKey;
    if (key.type() == CryptoKeyRSAComponents::Type::Public)
        return CryptoKeyRSAComponents::createPublic(key.modulus(), key.exponent());
    return CryptoKeyRSAComponents::createPrivateWithAdditionalData(key.modulus(), key.exponent(), key.privateExponent(), key.firstPrimeInfo(), key.secondPrimeInfo(), { });
}

// PKCS #1 v1.5 signatures without a salt length, PSS ones with it.
static ExceptionOr<Vector<uint8_t>> signRSA(const CryptoKeyRSA& key, const Vector<uint8_t>& data, std::optional<size_t> saltLength)
{
    auto digest = CryptoSOS2::digest(digestInfo(key.hashAlgorithmIdentifier()), data.span());
    auto type = digestType(key);
    RSAContext context;
    if (!digest || (saltLength && *saltLength > INT_MAX) || !load(context, *key.platformKey(), saltLength ? MBEDTLS_RSA_PKCS_V21 : MBEDTLS_RSA_PKCS_V15, type))
        return Exception { ExceptionCode::OperationError };
    Vector<uint8_t> signature(mbedtls_rsa_get_len(&context.value));
    int result = saltLength
        ? mbedtls_rsa_rsassa_pss_sign_ext(&context.value, randomBytes, nullptr, type, digest->size(), digest->span().data(), static_cast<int>(*saltLength), signature.mutableSpan().data())
        : mbedtls_rsa_rsassa_pkcs1_v15_sign(&context.value, randomBytes, nullptr, type, digest->size(), digest->span().data(), signature.mutableSpan().data());
    if (result)
        return Exception { ExceptionCode::OperationError };
    return signature;
}

static bool verifyRSA(const CryptoKeyRSA& key, const Vector<uint8_t>& signature, const Vector<uint8_t>& data, std::optional<size_t> saltLength)
{
    auto digest = CryptoSOS2::digest(digestInfo(key.hashAlgorithmIdentifier()), data.span());
    auto type = digestType(key);
    RSAContext context;
    // Mbed TLS reads a whole modulus worth of signature.
    if (!digest || (saltLength && *saltLength > INT_MAX) || !load(context, *key.platformKey(), saltLength ? MBEDTLS_RSA_PKCS_V21 : MBEDTLS_RSA_PKCS_V15, type)
        || signature.size() != mbedtls_rsa_get_len(&context.value))
        return false;
    return !(saltLength
        ? mbedtls_rsa_rsassa_pss_verify_ext(&context.value, type, digest->size(), digest->span().data(), type, static_cast<int>(*saltLength), signature.span().data())
        : mbedtls_rsa_rsassa_pkcs1_v15_verify(&context.value, type, digest->size(), digest->span().data(), signature.span().data()));
}

ExceptionOr<Vector<uint8_t>> CryptoAlgorithmRSASSA_PKCS1_v1_5::platformSign(const CryptoKeyRSA& key, const Vector<uint8_t>& data)
{
    return signRSA(key, data, std::nullopt);
}

ExceptionOr<bool> CryptoAlgorithmRSASSA_PKCS1_v1_5::platformVerify(const CryptoKeyRSA& key, const Vector<uint8_t>& signature, const Vector<uint8_t>& data)
{
    return verifyRSA(key, signature, data, std::nullopt);
}

ExceptionOr<Vector<uint8_t>> CryptoAlgorithmRSA_PSS::platformSign(const CryptoAlgorithmRsaPssParams& parameters, const CryptoKeyRSA& key, const Vector<uint8_t>& data)
{
    return signRSA(key, data, parameters.saltLength);
}

ExceptionOr<bool> CryptoAlgorithmRSA_PSS::platformVerify(const CryptoAlgorithmRsaPssParams& parameters, const CryptoKeyRSA& key, const Vector<uint8_t>& signature, const Vector<uint8_t>& data)
{
    return verifyRSA(key, signature, data, parameters.saltLength);
}

ExceptionOr<Vector<uint8_t>> CryptoAlgorithmRSA_OAEP::platformEncrypt(const CryptoAlgorithmRsaOaepParams& parameters, const CryptoKeyRSA& key, const Vector<uint8_t>& plainText)
{
    auto& label = parameters.labelVector();
    RSAContext context;
    if (!load(context, *key.platformKey(), MBEDTLS_RSA_PKCS_V21, digestType(key)))
        return Exception { ExceptionCode::OperationError };
    Vector<uint8_t> cipherText(mbedtls_rsa_get_len(&context.value));
    if (mbedtls_rsa_rsaes_oaep_encrypt(&context.value, randomBytes, nullptr, label.span().data(), label.size(), plainText.size(), plainText.span().data(), cipherText.mutableSpan().data()))
        return Exception { ExceptionCode::OperationError };
    return cipherText;
}

ExceptionOr<Vector<uint8_t>> CryptoAlgorithmRSA_OAEP::platformDecrypt(const CryptoAlgorithmRsaOaepParams& parameters, const CryptoKeyRSA& key, const Vector<uint8_t>& cipherText)
{
    auto& label = parameters.labelVector();
    RSAContext context;
    // Mbed TLS reads a whole modulus worth of cipher text.
    if (!load(context, *key.platformKey(), MBEDTLS_RSA_PKCS_V21, digestType(key)) || cipherText.size() != mbedtls_rsa_get_len(&context.value))
        return Exception { ExceptionCode::OperationError };
    Vector<uint8_t> plainText(cipherText.size());
    size_t length;
    if (mbedtls_rsa_rsaes_oaep_decrypt(&context.value, randomBytes, nullptr, label.span().data(), label.size(), &length, cipherText.span().data(), plainText.mutableSpan().data(), plainText.size()))
        return Exception { ExceptionCode::OperationError };
    plainText.shrink(length);
    return plainText;
}

} // namespace WebCore
