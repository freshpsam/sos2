#ifndef SOS2_DESKTOP_REMOTE_H
#define SOS2_DESKTOP_REMOTE_H
#include "kernel_graphics.h"

bool desktop_remote_switch_at(unsigned x, unsigned y);
void desktop_remote_toggle(void);
void desktop_remote_render(struct framebuffer *);
#endif
