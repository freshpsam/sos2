#pragma once
/* TLS 1.2 and 1.3 over SOS2's sockets, with servers verified by the image's
 * root store: for the HTTP client of the browser and Shell (client.cpp), and
 * for Update. */
#include <mbedtls/platform_time.h> /* mbedtls_ms_time(): the monotonic clock */
#include <mbedtls/ssl.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Sets a client's configuration up, which offers HTTP/1.1 and before it, if
 * h2, HTTP/2. False if the root store cannot be read: a later call tries
 * again. */
bool tls_configure(mbedtls_ssl_config *, bool h2);
/* mbedTLS's I/O callbacks (mbedtls_ssl_set_bio) for the socket whose handle is
 * at context: the bytes moved, MBEDTLS_ERR_SSL_WANT_READ or _WANT_WRITE while
 * it waits, or an error. */
int tls_send(void *context, const unsigned char *data, size_t size);
int tls_receive(void *context, unsigned char *data, size_t size);
/* The socket was not ready: the same call goes on later. */
static inline bool tls_waiting(int result) {
    return result == MBEDTLS_ERR_SSL_WANT_READ || result == MBEDTLS_ERR_SSL_WANT_WRITE;
}
/* Random bytes from the kernel's generator, any number of them. */
bool tls_random(void *out, size_t size);

#ifdef __cplusplus
}
#endif
