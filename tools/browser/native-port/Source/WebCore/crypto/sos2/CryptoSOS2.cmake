# Web Crypto on Mbed TLS, the TLS library the browser already links. Ed25519
# and X25519 use a small field implementation of their own (Curve25519SOS2).
set(SOS2_CRYPTO_SOURCES
    crypto/sos2/CryptoAlgorithmsSOS2.cpp
    crypto/sos2/CryptoClientSOS2.cpp
    crypto/sos2/CryptoKeyECSOS2.cpp
    crypto/sos2/CryptoKeyOKPSOS2.cpp
    crypto/sos2/CryptoKeyRSASOS2.cpp
    crypto/sos2/CryptoUtilitiesSOS2.cpp
    crypto/sos2/Curve25519SOS2.cpp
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
