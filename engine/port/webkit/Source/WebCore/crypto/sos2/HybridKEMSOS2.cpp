#include "config.h"
#include "HybridKEMSOS2.h"

#include "CryptoUtilitiesSOS2.h"
#include "Curve25519SOS2.h"
#include "KeccakSOS2.h"
#include "MLKEMSOS2.h"

#include <cstring>
#include <mbedtls/ecdh.h>

namespace WebCore::HybridKEM {

using namespace CryptoSOS2;

// A concrete instance (section 4): its ML-KEM, its nominal group (3.1) by
// Mbed TLS curve, or none for Curve25519, with the group's Nseed, Nscalar
// (also Nss) and Nelem, and the combiner's label.
struct Instance {
    CryptoAlgorithmIdentifier pq;
    mbedtls_ecp_group_id curve;
    size_t groupSeedSize;
    size_t scalarSize;
    size_t elementSize;
    std::span<const uint8_t> label;
};

static Instance instance(CryptoAlgorithmIdentifier identifier)
{
    static constexpr uint8_t p256Label[] = { 'M', 'L', 'K', 'E', 'M', '7', '6', '8', '-', 'P', '2', '5', '6' };
    static constexpr uint8_t x25519Label[] = { '\\', '.', '/', '/', '^', '\\' };
    static constexpr uint8_t p384Label[] = { 'M', 'L', 'K', 'E', 'M', '1', '0', '2', '4', '-', 'P', '3', '8', '4' };
    switch (identifier) {
    case CryptoAlgorithmIdentifier::MLKEM768_P256:
        return { CryptoAlgorithmIdentifier::ML_KEM_768, MBEDTLS_ECP_DP_SECP256R1, 128, 32, 65, p256Label };
    case CryptoAlgorithmIdentifier::MLKEM768_X25519:
        return { CryptoAlgorithmIdentifier::ML_KEM_768, MBEDTLS_ECP_DP_NONE, 32, 32, 32, x25519Label };
    default: // MLKEM1024_P384
        return { CryptoAlgorithmIdentifier::ML_KEM_1024, MBEDTLS_ECP_DP_SECP384R1, 48, 48, 97, p384Label };
    }
}

static constexpr size_t maximumGroupSeedSize = 128;
static constexpr size_t maximumScalarSize = 48;
static constexpr size_t maximumElementSize = 97;

// With the scalar RandomScalar(seed) (3.1): Exp(g, scalar) into ownElement and,
// given peerElement, ElementToSharedSecret(Exp(peerElement, scalar)) into
// secret. False for a peerElement that is not a valid point or a seed with no
// block that is a scalar from 1 to n - 1, with nothing written.
static bool exponentiate(const Instance& instance, std::span<const uint8_t> seed, std::span<uint8_t> ownElement, std::span<const uint8_t> peerElement, std::span<uint8_t> secret)
{
    if (instance.curve == MBEDTLS_ECP_DP_NONE) {
        // X25519, whose RandomScalar and ElementToSharedSecret are the identity.
        auto scalar = seed.first<32>();
        Curve25519::x25519PublicKey(ownElement.first<32>(), scalar);
        if (!peerElement.empty())
            Curve25519::x25519(secret.first<32>(), scalar, peerElement.first<32>());
        return true;
    }

    // Numbers wipe themselves as they go. A peer element has to be 04 || X || Y with X and Y below
    // p, on the curve and not the point at infinity.
    ECGroup group;
    ECPoint peer;
    ECPoint result;
    MPI scalar;
    MPI sharedX;
    if (mbedtls_ecp_group_load(&group.value, instance.curve)
        || (!peerElement.empty() && (mbedtls_ecp_point_read_binary(&group.value, &peer.value, peerElement.data(), peerElement.size()) || mbedtls_ecp_check_pubkey(&group.value, &peer.value))))
        return false;
    // Big-endian blocks of Nscalar bytes, the first in range.
    size_t offset = 0;
    for (; offset < seed.size(); offset += instance.scalarSize) {
        if (!mbedtls_mpi_read_binary(&scalar.value, seed.data() + offset, instance.scalarSize) && !mbedtls_ecp_check_privkey(&group.value, &scalar.value))
            break;
    }
    size_t length;
    return offset < seed.size()
        && !mbedtls_ecp_mul(&group.value, &result.value, &scalar.value, &group.value.G, randomBytes, nullptr)
        && (peerElement.empty() || !mbedtls_ecdh_compute_shared(&group.value, &sharedX.value, &peer.value, &scalar.value, randomBytes, nullptr))
        && !mbedtls_ecp_point_write_binary(&group.value, &result.value, MBEDTLS_ECP_PF_UNCOMPRESSED, &length, ownElement.data(), ownElement.size())
        && (peerElement.empty() || !mbedtls_mpi_write_binary(&sharedX.value, secret.data(), instance.scalarSize));
}

size_t publicKeySize(CryptoAlgorithmIdentifier identifier)
{
    auto instance = HybridKEM::instance(identifier);
    return MLKEM::publicKeySize(instance.pq) + instance.elementSize;
}

size_t ciphertextSize(CryptoAlgorithmIdentifier identifier)
{
    auto instance = HybridKEM::instance(identifier);
    return MLKEM::ciphertextSize(instance.pq) + instance.elementSize;
}

size_t randomnessSize(CryptoAlgorithmIdentifier identifier)
{
    return MLKEM::randomnessSize + instance(identifier).groupSeedSize;
}

void publicKeyFromSeed(CryptoAlgorithmIdentifier identifier, std::span<uint8_t> publicKey, std::span<const uint8_t, seedSize> seed)
{
    if (publicKey.size() != publicKeySize(identifier))
        return;
    // expandDecapsKeyG: seed_PQ || seed_T = SHAKE256(seed).
    auto instance = HybridKEM::instance(identifier);
    uint8_t expandedBuffer[MLKEM::seedSize + maximumGroupSeedSize];
    auto expanded = std::span { expandedBuffer }.first(MLKEM::seedSize + instance.groupSeedSize);
    Keccak::shake(256, expanded, { seed });
    size_t pqSize = MLKEM::publicKeySize(instance.pq);
    uint8_t element[maximumElementSize];
    if (exponentiate(instance, expanded.subspan(MLKEM::seedSize), std::span { element }.first(instance.elementSize), { }, { })) {
        MLKEM::publicKeyFromSeed(instance.pq, publicKey.first(pqSize), expanded.first<MLKEM::seedSize>());
        memcpy(publicKey.data() + pqSize, element, instance.elementSize);
    } else
        memset(publicKey.data(), 0, publicKey.size());
    zeroize(expandedBuffer);
}

bool encapsulate(CryptoAlgorithmIdentifier identifier, std::span<uint8_t> ciphertext, std::span<uint8_t, sharedSecretSize> sharedSecret, std::span<const uint8_t> publicKey, std::span<const uint8_t> randomness)
{
    if (publicKey.size() != publicKeySize(identifier) || ciphertext.size() != ciphertextSize(identifier) || randomness.size() != randomnessSize(identifier))
        return false;
    // ML-KEM takes the first 32 bytes of randomness, RandomScalar the rest.
    auto instance = HybridKEM::instance(identifier);
    size_t pqKeySize = MLKEM::publicKeySize(instance.pq);
    size_t pqCiphertextSize = MLKEM::ciphertextSize(instance.pq);
    auto groupPublicKey = publicKey.subspan(pqKeySize);
    uint8_t element[maximumElementSize];
    uint8_t groupSecretBuffer[maximumScalarSize];
    uint8_t pqSecret[MLKEM::sharedSecretSize];
    auto groupCiphertext = std::span { element }.first(instance.elementSize);
    auto groupSecret = std::span { groupSecretBuffer }.first(instance.scalarSize);
    bool success = exponentiate(instance, randomness.subspan(MLKEM::randomnessSize), groupCiphertext, groupPublicKey, groupSecret)
        && MLKEM::encapsulate(instance.pq, ciphertext.first(pqCiphertextSize), pqSecret, publicKey.first(pqKeySize), randomness.first<MLKEM::randomnessSize>());
    if (success) {
        memcpy(ciphertext.data() + pqCiphertextSize, element, instance.elementSize);
        // C2PRICombiner (draft-irtf-cfrg-hybrid-kems 5.1.3) with SHA3-256.
        Keccak::sha3(sharedSecret, { pqSecret, groupSecret, groupCiphertext, groupPublicKey, instance.label });
    }
    zeroize(groupSecretBuffer, pqSecret);
    return success;
}

bool decapsulate(CryptoAlgorithmIdentifier identifier, std::span<uint8_t, sharedSecretSize> sharedSecret, std::span<const uint8_t, seedSize> seed, std::span<const uint8_t> ciphertext)
{
    if (ciphertext.size() != ciphertextSize(identifier))
        return false;
    auto instance = HybridKEM::instance(identifier);
    uint8_t expandedBuffer[MLKEM::seedSize + maximumGroupSeedSize];
    auto expanded = std::span { expandedBuffer }.first(MLKEM::seedSize + instance.groupSeedSize);
    Keccak::shake(256, expanded, { seed });
    size_t pqCiphertextSize = MLKEM::ciphertextSize(instance.pq);
    auto groupCiphertext = ciphertext.subspan(pqCiphertextSize);
    uint8_t element[maximumElementSize];
    uint8_t groupSecretBuffer[maximumScalarSize];
    uint8_t pqSecret[MLKEM::sharedSecretSize];
    auto groupPublicKey = std::span { element }.first(instance.elementSize);
    auto groupSecret = std::span { groupSecretBuffer }.first(instance.scalarSize);
    bool success = exponentiate(instance, expanded.subspan(MLKEM::seedSize), groupPublicKey, groupCiphertext, groupSecret)
        && MLKEM::decapsulate(instance.pq, pqSecret, expanded.first<MLKEM::seedSize>(), ciphertext.first(pqCiphertextSize));
    if (success)
        Keccak::sha3(sharedSecret, { pqSecret, groupSecret, groupCiphertext, groupPublicKey, instance.label });
    zeroize(expandedBuffer, groupSecretBuffer, pqSecret);
    return success;
}

} // namespace WebCore::HybridKEM
