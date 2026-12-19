#ifndef SOS2_ARCH_KERNEL_SWITCH_H
#define SOS2_ARCH_KERNEL_SWITCH_H
#include "platform.h"

/* Saves this kernel context's stack pointer in *save and resumes the one at
 * restore (arch/x86/entry.S). */
void kernel_switch(uintptr_t *save, uintptr_t restore);

/* The first stack pointer of a kernel context that kernel_switch starts at
 * entry, on a 16-byte aligned stack ending at top: it pops edi, esi, ebx and
 * ebp, then returns to entry with the stack as a call leaves it (4 below a
 * 16-byte boundary). entry never returns. */
static inline uintptr_t arch_kernel_frame(unsigned char *top, void (*entry)(void)) {
    uint32_t *frame = (uint32_t *)top - 6;
    memset(frame, 0, 6 * sizeof(*frame));
    frame[4] = (uintptr_t)entry;
    return (uintptr_t)frame;
}
#endif
