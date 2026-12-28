#ifndef SOS2_WIFI_PORT_H
#define SOS2_WIFI_PORT_H
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include "process/kernel_io.h"
/* hostap's and Mbed TLS's platform (kernel/wifi/port.c). One serialized radio
 * service owns the bounded authentication arena and timers. */
void wifi_port_tick(uint64_t);
void wifi_port_reset(void);
bool wifi_port_failed(void);
void *wifi_os_malloc(size_t);
void *wifi_os_zalloc(size_t);
void *wifi_os_realloc(void *, size_t);
void wifi_os_free(void *);
void *wifi_crypto_calloc(size_t, size_t);
int wifi_crypto_random(void *, unsigned char *, size_t);
#endif
