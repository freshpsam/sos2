#include "config.h"
#include "CryptoUtilitiesSOS2.h"

#include "CryptoAlgorithmAESCBC.h"
#include "CryptoAlgorithmAESCFB.h"
#include "CryptoAlgorithmAESCTR.h"
#include "CryptoAlgorithmAESGCM.h"
#include "CryptoAlgorithmAESKW.h"
#include "CryptoAlgorithmAesCbcCfbParams.h"
#include "CryptoAlgorithmAesCtrParams.h"
#include "CryptoAlgorithmAesGcmParams.h"
#include "CryptoAlgorithmECDH.h"
#include "CryptoAlgorithmECDSA.h"
#include "CryptoAlgorithmEd25519.h"
#include "CryptoAlgorithmHKDF.h"
#include "CryptoAlgorithmHMAC.h"
#include "CryptoAlgorithmHkdfParams.h"
#include "CryptoAlgorithmPBKDF2.h"
#include "CryptoAlgorithmPbkdf2Params.h"
#include "CryptoAlgorithmRSASSA_PKCS1_v1_5.h"
#include "CryptoAlgorithmRSA_OAEP.h"
#include "CryptoAlgorithmRSA_PSS.h"
#include "CryptoAlgorithmRegistry.h"
#include "CryptoAlgorithmSHA1.h"
#include "CryptoAlgorithmSHA256.h"
#include "CryptoAlgorithmSHA384.h"
#include "CryptoAlgorithmSHA512.h"
#include "CryptoAlgorithmX25519.h"
#include "CryptoAlgorithmsModernSOS2.h"
#include "CryptoKeyAES.h"
#include "CryptoKeyHMAC.h"
#include "CryptoKeyRaw.h"
#include <mbedtls/gcm.h>
#include <mbedtls/hkdf.h>
#include <wtf/CryptographicUtilities.h>

namespace WebCore {

using namespace CryptoSOS2;

// The algorithms WebKit's GCrypt ports offer, AES-CFB not one of them, and
// the modern ones (CryptoAlgorithmsModernSOS2).
void CryptoAlgorithmRegistry::platformRegisterAlgorithms()
{
    registerAlgorithm<CryptoAlgorithmAESCBC>();
    registerAlgorithm<CryptoAlgorithmAESCTR>();
    registerAlgorithm<CryptoAlgorithmAESGCM>();
    registerAlgorithm<CryptoAlgorithmAESKW>();
    registerAlgorithm<CryptoAlgorithmECDH>();
    registerAlgorithm<CryptoAlgorithmECDSA>();
    registerAlgorithm<CryptoAlgorithmEd25519>();
    registerAlgorithm<CryptoAlgorithmHKDF>();
    registerAlgorithm<CryptoAlgorithmHMAC>();
    registerAlgorithm<CryptoAlgorithmPBKDF2>();
    registerAlgorithm<CryptoAlgorithmRSASSA_PKCS1_v1_5>();
    registerAlgorithm<CryptoAlgorithmRSA_OAEP>();
    registerAlgorithm<CryptoAlgorithmRSA_PSS>();
    registerAlgorithm<CryptoAlgorithmSHA1>();
    registerAlgorithm<CryptoAlgorithmSHA256>();
    registerAlgorithm<CryptoAlgorithmSHA384>();
    registerAlgorithm<CryptoAlgorithmSHA512>();
    registerAlgorithm<CryptoAlgorithmX25519>();
    for (auto& algorithm : modernCryptoAlgorithms())
        registerAlgorithm(algorithm.name, algorithm.identifier, algorithm.create);
}

ExceptionOr<Vector<uint8_t>> CryptoAlgorithmAESCBC::platformEncrypt(const CryptoAlgorithmAesCbcCfbParams& parameters, const CryptoKeyAES& key, const Vector<uint8_t>& plainText, Padding padding)
{
    return operationResult(aesCBC(key.key().span(), parameters.ivVector().span(), plainText.span(), true, padding == Padding::Yes));
}

ExceptionOr<Vector<uint8_t>> CryptoAlgorithmAESCBC::platformDecrypt(const CryptoAlgorithmAesCbcCfbParams& parameters, const CryptoKeyAES& key, const Vector<uint8_t>& cipherText, Padding padding)
{
    return operationResult(aesCBC(key.key().span(), parameters.ivVector().span(), cipherText.span(), false, padding == Padding::Yes));
}

// AES-CFB, which the Web Crypto standard dropped, is not registered: its
// class is still built, and these keep its calls linked.
ExceptionOr<Vector<uint8_t>> CryptoAlgorithmAESCFB::platformEncrypt(const CryptoAlgorithmAesCbcCfbParams&, const CryptoKeyAES&, const Vector<uint8_t>&)
{
    return Exception { ExceptionCode::NotSupportedError };
}

ExceptionOr<Vector<uint8_t>> CryptoAlgorithmAESCFB::platformDecrypt(const CryptoAlgorithmAesCbcCfbParams&, const CryptoKeyAES&, const Vector<uint8_t>&)
{
    return Exception { ExceptionCode::NotSupportedError };
}

ExceptionOr<Vector<uint8_t>> CryptoAlgorithmAESCTR::platformEncrypt(const CryptoAlgorithmAesCtrParams& parameters, const CryptoKeyAES& key, const Vector<uint8_t>& plainText)
{
    return operationResult(aesCTR(key.key().span(), parameters.counterVector().span(), parameters.length, plainText.span()));
}

ExceptionOr<Vector<uint8_t>> CryptoAlgorithmAESCTR::platformDecrypt(const CryptoAlgorithmAesCtrParams& parameters, const CryptoKeyAES& key, const Vector<uint8_t>& cipherText)
{
    return operationResult(aesCTR(key.key().span(), parameters.counterVector().span(), parameters.length, cipherText.span()));
}

// The tag follows the cipher text, as Web Crypto hands both around.
static std::optional<Vector<uint8_t>> aesGCM(const CryptoAlgorithmAesGcmParams& parameters, const CryptoKeyAES& key, const Vector<uint8_t>& input, bool encrypt)
{
    using GCMContext = Scoped<mbedtls_gcm_context, mbedtls_gcm_init, mbedtls_gcm_free>;
    GCMContext context;
    size_t tagLength = parameters.tagLength.value_or(0) / 8;
    auto& iv = parameters.ivVector();
    auto& additionalData = parameters.additionalDataVector();
    if (!encrypt && input.size() < tagLength)
        return std::nullopt;
    size_t length = encrypt ? input.size() : input.size() - tagLength;
    Vector<uint8_t> output(encrypt ? length + tagLength : length);
    auto* data = output.mutableSpan().data();
    prepareAES();
    if (mbedtls_gcm_setkey(&context.value, MBEDTLS_CIPHER_ID_AES, key.key().span().data(), key.key().size() * 8))
        return std::nullopt;
    int result = encrypt
        ? mbedtls_gcm_crypt_and_tag(&context.value, MBEDTLS_GCM_ENCRYPT, length, iv.span().data(), iv.size(), additionalData.span().data(), additionalData.size(), input.span().data(), data, tagLength, data + length)
        : mbedtls_gcm_auth_decrypt(&context.value, length, iv.span().data(), iv.size(), additionalData.span().data(), additionalData.size(), input.span().data() + length, tagLength, input.span().data(), data);
    if (result)
        return std::nullopt;
    return output;
}

ExceptionOr<Vector<uint8_t>> CryptoAlgorithmAESGCM::platformEncrypt(const CryptoAlgorithmAesGcmParams& parameters, const CryptoKeyAES& key, const Vector<uint8_t>& plainText)
{
    return operationResult(aesGCM(parameters, key, plainText, true));
}

ExceptionOr<Vector<uint8_t>> CryptoAlgorithmAESGCM::platformDecrypt(const CryptoAlgorithmAesGcmParams& parameters, const CryptoKeyAES& key, const Vector<uint8_t>& cipherText)
{
    return operationResult(aesGCM(parameters, key, cipherText, false));
}

ExceptionOr<Vector<uint8_t>> CryptoAlgorithmAESKW::platformWrapKey(const CryptoKeyAES& key, const Vector<uint8_t>& data)
{
    return operationResult(aesKeyWrap(key.key().span(), data.span(), true));
}

ExceptionOr<Vector<uint8_t>> CryptoAlgorithmAESKW::platformUnwrapKey(const CryptoKeyAES& key, const Vector<uint8_t>& data)
{
    return operationResult(aesKeyWrap(key.key().span(), data.span(), false));
}

static std::optional<Vector<uint8_t>> hmac(const CryptoKeyHMAC& key, const Vector<uint8_t>& data)
{
    auto* info = digestInfo(key.hashAlgorithmIdentifier());
    if (!info)
        return std::nullopt;
    Vector<uint8_t> result(mbedtls_md_get_size(info));
    if (mbedtls_md_hmac(info, key.key().span().data(), key.key().size(), data.span().data(), data.size(), result.mutableSpan().data()))
        return std::nullopt;
    return result;
}

ExceptionOr<Vector<uint8_t>> CryptoAlgorithmHMAC::platformSign(const CryptoKeyHMAC& key, const Vector<uint8_t>& data)
{
    return operationResult(hmac(key, data));
}

ExceptionOr<bool> CryptoAlgorithmHMAC::platformVerify(const CryptoKeyHMAC& key, const Vector<uint8_t>& signature, const Vector<uint8_t>& data)
{
    auto expected = hmac(key, data);
    if (!expected)
        return Exception { ExceptionCode::OperationError };
    // In constant time, so timing tells nothing of the expected signature.
    return signature.size() == expected->size() && !constantTimeMemcmp(expected->span(), signature.span());
}

ExceptionOr<Vector<uint8_t>> CryptoAlgorithmHKDF::platformDeriveBits(const CryptoAlgorithmHkdfParams& parameters, const CryptoKeyRaw& key, size_t length)
{
    auto* info = digestInfo(parameters.hashIdentifier);
    if (!info || length / 8 > 255 * static_cast<size_t>(mbedtls_md_get_size(info)))
        return Exception { ExceptionCode::OperationError };
    auto& salt = parameters.saltVector();
    auto& context = parameters.infoVector();
    Vector<uint8_t> result(length / 8);
    if (mbedtls_hkdf(info, salt.span().data(), salt.size(), key.key().span().data(), key.key().size(), context.span().data(), context.size(), result.mutableSpan().data(), result.size()))
        return Exception { ExceptionCode::OperationError };
    return result;
}

ExceptionOr<Vector<uint8_t>> CryptoAlgorithmPBKDF2::platformDeriveBits(const CryptoAlgorithmPbkdf2Params& parameters, const CryptoKeyRaw& key, size_t length)
{
    return operationResult(pbkdf2(digestInfo(parameters.hashIdentifier), key.key().span(), parameters.saltVector().span(), parameters.iterations, length / 8));
}

} // namespace WebCore
