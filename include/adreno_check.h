#ifndef SOS2_ADRENO_CHECK_H
#define SOS2_ADRENO_CHECK_H
#include <stdbool.h>
#include <stdint.h>

/* The Adreno 3xx command checker (kernel/protection/adreno_check.c): what a
 * page's command buffers may hold before the GPU runs them. The GPU's command
 * processor reaches the GPU's registers, and through them its SMMU, so a
 * page's buffers are copied into kernel memory and checked there, and only
 * the forms Mesa's freedreno emits for an A3xx pass: about a dozen packets,
 * each at exactly the length its fields imply, and register writes to the
 * pipeline's state alone. */

/* An indirect-buffer packet in a checked buffer: the index of its address
 * word, and the buffer it calls. */
struct adreno_call {
    uint32_t at, address, dwords;
};

/* Whether dwords of commands pass: a buffer a page submits (nested false;
 * its calls go to calls[], at most max of them, *count set) or one such a
 * buffer calls (nested true; it may call none). They fail on a packet that
 * runs past the end, a packet type never allowed (type 1, a type 2 with
 * bits), a type-3 opcode not on the list or at a length or with fields not
 * allowed, a type-0 write to a register not on the list, a call from a
 * called buffer, or more calls than max. */
bool adreno_check(const uint32_t *words, uint32_t dwords, bool nested, struct adreno_call *calls,
                  unsigned max, unsigned *count);
#endif
