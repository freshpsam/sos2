#ifndef SOS2_ENTROPY_H
#define SOS2_ENTROPY_H
#include "boot/devices.h"

/* The kernel's random numbers (entropy.c): one generator, seeded from the
 * board's source of randomness. */
void entropy_init(const struct platform_devices *);
bool entropy_available(void);
/* Stable diagnostic for the current failure, or NULL while available. */
const char *entropy_error(void);
/* On the service worker, where the source may take seconds: seeds the
 * generator unless it is. False: no randomness. */
bool entropy_seed(void);
/* At most 256 bytes, after entropy_seed. */
size_t entropy_read(void *output, size_t size);
/* The same at once and from anywhere on CPU 0, or 0 while it is not seeded. */
size_t entropy_read_now(void *output, size_t size);
/* Whether the generator is due for another seed, on the service worker. */
bool entropy_pending(void);
void entropy_service(void);

/* The board's source. Both return NULL, or why there is no randomness, for good. */
struct entropy_source {
    const char *(*start)(const struct platform_devices *);
    const char *(*collect)(uint8_t *seed, size_t size);
    /* collect takes so long that it waits for the service worker. */
    bool slow;
};
extern const struct entropy_source entropy_source;
#endif
