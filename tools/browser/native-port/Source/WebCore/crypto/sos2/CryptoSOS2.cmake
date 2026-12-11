# Web Crypto on Mbed TLS, the TLS library the browser already links. Ed25519,
# X25519, Ed448 and X448 use small field implementations of their own
# (Curve25519SOS2, Curve448SOS2); the modern algorithms' AES-OCB, Keccak and
# Argon2 are SOS2's too.
set(SOS2_CRYPTO_SOURCES
    crypto/sos2/AesOcbSOS2.cpp
    crypto/sos2/Argon2SOS2.cpp
    crypto/sos2/CryptoAlgorithmsModernSOS2.cpp
    crypto/sos2/CryptoAlgorithmsSOS2.cpp
    crypto/sos2/CryptoClientSOS2.cpp
    crypto/sos2/CryptoKeyECSOS2.cpp
    crypto/sos2/CryptoKeyOKPSOS2.cpp
    crypto/sos2/CryptoKeyRSASOS2.cpp
    crypto/sos2/CryptoUtilitiesSOS2.cpp
    crypto/sos2/Curve25519SOS2.cpp
    crypto/sos2/Curve448SOS2.cpp
    crypto/sos2/KeccakSOS2.cpp
    crypto/sos2/SerializedCryptoKeyWrapSOS2.cpp
)
list(APPEND WebCore_SOURCES ${SOS2_CRYPTO_SOURCES})

# Pages seldom use it: ARM32 builds it for size, like WebCore's other crypto code.
if (WTF_CPU_ARM)
    set_source_files_properties(${SOS2_CRYPTO_SOURCES} PROPERTIES COMPILE_OPTIONS -Os)
endif ()

# The browser gives its pages this crypto client, for keys in structured clones.
list(APPEND WebCore_PRIVATE_FRAMEWORK_HEADERS
    crypto/sos2/CryptoClientSOS2.h
)
