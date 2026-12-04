#ifndef SOS2_RAMFB_H
#define SOS2_RAMFB_H
#include "graphics.h"
/* QEMU's ramfb as a screen width pixels wide (at most WEB_WIDTH_MAX) and
 * SCREEN_HEIGHT tall. */
bool ramfb_init(uintptr_t base, uint32_t width, struct framebuffer *fb);
#endif
