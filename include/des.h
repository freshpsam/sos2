#ifndef SOS2_DES_H
#define SOS2_DES_H
#include <stdint.h>

/* DES (FIPS 46-3), one block encrypted: only for VNC's password check
 * (kernel/net/remote_desktop.c), which no other cipher answers. Not for
 * anything that needs to stay secret. */
void des_encrypt(const uint8_t key[8], const uint8_t in[8], uint8_t out[8]);
#endif
