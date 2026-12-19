#pragma once

#include "CryptoAlgorithmIdentifier.h"
#include "ExceptionOr.h"
#include <optional>
#include <span>
#include <wtf/Vector.h>

#ifndef MBEDTLS_CONFIG_FILE
#define MBEDTLS_CONFIG_FILE "sos2/mbedtls_config.h"
#endif
#include <mbedtls/aes.h>
#include <mbedtls/bignum.h>
#include <mbedtls/md.h>

// What the Mbed TLS backend of Web Crypto shares. Every operation builds its
// own Mbed TLS contexts, so operations on worker threads share no state but
// Mbed TLS's AES tables, which prepareAES() fills once.
namespace WebCore::CryptoSOS2 {

// An Mbed TLS context set up and torn down with its scope.
template<typename T, void (*initialize)(T*), void (*destroy)(T*)>
struct Scoped {
    Scoped() { initialize(&value); }
    ~Scoped() { destroy(&value); }
    Scoped(const Scoped&) = delete;
    Scoped& operator=(const Scoped&) = delete;
    T value;
};
using MPI = Scoped<mbedtls_mpi, mbedtls_mpi_init, mbedtls_mpi_free>;
using AESContext = Scoped<mbedtls_aes_context, mbedtls_aes_init, mbedtls_aes_free>;

// Mbed TLS's random callback, fed by WTF's cryptographically secure generator.
int randomBytes(void*, unsigned char* output, size_t length);

// Mbed TLS fills its AES tables on first use with no lock or memory barrier:
// call this before setting up any AES key, as setAESKey() does.
void prepareAES();
// A 16, 24 or 32 byte key's schedule for encryption or for decryption.
bool setAESKey(AESContext&, std::span<const uint8_t> key, bool encrypt);

// The result, or the OperationError Web Crypto reports for any failed operation.
ExceptionOr<Vector<uint8_t>> operationResult(std::optional<Vector<uint8_t>>&&);

// The digest for a Web Crypto hash, or null for anything else.
const mbedtls_md_info_t* digestInfo(CryptoAlgorithmIdentifier);
std::optional<Vector<uint8_t>> digest(const mbedtls_md_info_t*, std::span<const uint8_t>);

// Unsigned big-endian bytes, zero-padded to length, or minimal without one.
Vector<uint8_t> bytes(const mbedtls_mpi&, size_t length = 0);
std::span<const uint8_t> withoutLeadingZeros(std::span<const uint8_t>);

// Reads DER elements one after the other.
class DERReader {
public:
    explicit DERReader(std::span<const uint8_t> data)
        : m_data(data)
    {
    }

    // The contents of the next element when it has this tag.
    std::optional<std::span<const uint8_t>> read(uint8_t tag);
    // A non-negative INTEGER, without leading zeros.
    std::optional<std::span<const uint8_t>> readUnsigned();
    std::span<const uint8_t> remaining() const { return m_data; }
    bool atEnd() const { return m_data.empty(); }

private:
    std::span<const uint8_t> m_data;
};

void appendDER(Vector<uint8_t>&, uint8_t tag, std::span<const uint8_t> contents);
void appendDERInteger(Vector<uint8_t>&, std::span<const uint8_t> unsignedValue);

// A SubjectPublicKeyInfo or a version 0 PrivateKeyInfo, taken apart.
struct KeyInfo {
    std::span<const uint8_t> algorithm; // The contents of the OID.
    std::span<const uint8_t> parameters; // The DER after the OID, if any.
    std::span<const uint8_t> key; // The public key's bits or the private key's octets.
};
std::optional<KeyInfo> parseSubjectPublicKeyInfo(std::span<const uint8_t>);
std::optional<KeyInfo> parsePrivateKeyInfo(std::span<const uint8_t>);
// algorithmIdentifier is a whole DER AlgorithmIdentifier.
Vector<uint8_t> encodeSubjectPublicKeyInfo(std::span<const uint8_t> algorithmIdentifier, std::span<const uint8_t> key);
Vector<uint8_t> encodePrivateKeyInfo(std::span<const uint8_t> algorithmIdentifier, std::span<const uint8_t> key);

// AES modes Mbed TLS is built without: CBC with optional PKCS #7 padding,
// CTR counting in the block's low counterBits, and RFC 3394 key wrap.
std::optional<Vector<uint8_t>> aesCBC(std::span<const uint8_t> key, std::span<const uint8_t> iv, std::span<const uint8_t>, bool encrypt, bool padding);
std::optional<Vector<uint8_t>> aesCTR(std::span<const uint8_t> key, std::span<const uint8_t> counter, size_t counterBits, std::span<const uint8_t>);
std::optional<Vector<uint8_t>> aesKeyWrap(std::span<const uint8_t> key, std::span<const uint8_t>, bool wrap);

std::optional<Vector<uint8_t>> pbkdf2(const mbedtls_md_info_t*, std::span<const uint8_t> password, std::span<const uint8_t> salt, size_t iterations, size_t length);

} // namespace WebCore::CryptoSOS2
