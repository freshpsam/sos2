#include "tls.h"
#include <mbedtls/psa_util.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>
#include <errno.h>
#include <sos2.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static mbedtls_x509_crt roots;

mbedtls_ms_time_t mbedtls_ms_time(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (mbedtls_ms_time_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

bool tls_random(void *out, size_t size) {
    for (unsigned char *at = out; size;) {
        size_t part = size < 256 ? size : 256; /* the most getentropy() gives */
        if (getentropy(at, part)) return false;
        at += part;
        size -= part;
    }
    return true;
}

/* All of mbedTLS's random numbers (MBEDTLS_PSA_CRYPTO_EXTERNAL_RNG). */
psa_status_t mbedtls_psa_external_get_random(mbedtls_psa_external_random_context_t *,
                                             uint8_t *out, size_t size, size_t *written) {
    *written = size;
    return tls_random(out, size) ? PSA_SUCCESS : PSA_ERROR_INSUFFICIENT_ENTROPY;
}

/* Reads the root store and starts PSA, once. */
static bool start(void) {
    static bool ready;
    if (ready) return true;
    /* DER certificates back to back (engine/__main__.py). */
    enum { ROOTS_MAX = 384 * 1024 };
    FILE *file = fopen("/certs/roots.der", "rb");
    unsigned char *der = file ? malloc(ROOTS_MAX) : NULL;
    size_t size = der ? fread(der, 1, ROOTS_MAX, file) : 0;
    ready = size && size < ROOTS_MAX && !ferror(file) && psa_crypto_init() == PSA_SUCCESS;
    if (file) fclose(file);
    mbedtls_x509_crt_init(&roots);
    /* Each is parsed for its own length, whatever follows it. */
    mbedtls_x509_crt *last = &roots;
    for (size_t at = 0; ready && at < size; at += last->raw.len) {
        ready = !mbedtls_x509_crt_parse_der(&roots, der + at, size - at);
        while (last->next) last = last->next;
    }
    free(der);
    if (!ready) mbedtls_x509_crt_free(&roots);
    return ready;
}

bool tls_configure(mbedtls_ssl_config *config, bool h2) {
    static const char *protocols[] = {"h2", "http/1.1", NULL};
    mbedtls_ssl_config_init(config);
    if (!start() ||
        mbedtls_ssl_config_defaults(config, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT) ||
        mbedtls_ssl_conf_alpn_protocols(config, protocols + !h2))
        return false;
    mbedtls_ssl_conf_authmode(config, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(config, &roots, NULL);
    mbedtls_ssl_conf_rng(config, mbedtls_psa_get_random, MBEDTLS_PSA_RANDOM_STATE);
    mbedtls_ssl_conf_min_tls_version(config, MBEDTLS_SSL_VERSION_TLS1_2);
    /* mbedtls_ssl_read() tells of a new TLS 1.3 ticket. */
    mbedtls_ssl_conf_tls13_enable_signal_new_session_tickets(
        config, MBEDTLS_SSL_TLS1_3_SIGNAL_NEW_SESSION_TICKETS_ENABLED);
    return true;
}

int tls_send(void *context, const unsigned char *data, size_t size) {
    int result = sos2_net_write(*(int *)context, data, size);
    if (result < 0)
        return result == -EAGAIN ? MBEDTLS_ERR_SSL_WANT_WRITE : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    return result;
}

int tls_receive(void *context, unsigned char *data, size_t size) {
    int result = sos2_net_read(*(int *)context, data, size);
    if (result < 0)
        return result == -EAGAIN ? MBEDTLS_ERR_SSL_WANT_READ : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    return result;
}
