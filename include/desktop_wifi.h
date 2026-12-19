#ifndef SOS2_DESKTOP_WIFI_H
#define SOS2_DESKTOP_WIFI_H
#include "kernel_graphics.h"
#include "user_abi.h"
void desktop_wifi_open(void);
void desktop_wifi_close(void);
bool desktop_wifi_editing(void);
void desktop_wifi_hide_keyboard(void);
void desktop_wifi_pointer(const struct pointer_event *, bool press, bool release);
void desktop_wifi_key(const struct user_event *, char text);
void desktop_wifi_render(struct framebuffer *);
#endif
