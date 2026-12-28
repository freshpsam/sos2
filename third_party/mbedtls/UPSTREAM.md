# Mbed TLS arithmetic for native Wi-Fi

The unmodified bignum and P-256 code of Mbed TLS 3.6.7, for the kernel's Wi-Fi
(the browser's Mbed TLS is a download of its own, `engine/sources.json`), with
only the headers it opens as `kernel/wifi/mbedtls_config.h` configures it. No
TLS or OS layer is built. Allocation, random numbers and zeroization are
SOS2's.

Source: https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-3.6.7/mbedtls-3.6.7.tar.bz2
SHA-256: `a7e8bcbec0e6f761b4af24f25677626b35f762f68eef79c08677a363212d11f6`

Apache-2.0 licensed; see LICENSE and the file headers.
