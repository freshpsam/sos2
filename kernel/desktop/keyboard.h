#ifndef SOS2_KEYBOARD_H
#define SOS2_KEYBOARD_H
#include <stdbool.h>
#include <stdint.h>
#include "user_abi.h"

/* The desktop's keyboard (keyboard.c), whichever keys feed it: USB's
 * (kernel/usb/hid.c), a PC's PS/2 ones (boards/v86/ps2.c) or QEMU's
 * (boards/qemu/input.c). A Linux key code pressed, again while it is held, or
 * released. */
void keyboard_key(uint8_t code, bool down);
/* Every key let go, as when a keyboard is gone or events were lost. */
void keyboard_reset(void);
/* The next event: modifiers from the keys held, Caps Lock toggled on its
 * press, and the last key repeated after 450 ms every 40. */
bool keyboard_poll(struct user_event *event);

/* Keys by their Linux codes, on the US layout (sos2/us_keys.h). */
bool key_is_modifier(unsigned code);
unsigned key_modifiers(const bool held[256]);
/* The key a character is on, or 0, and whether Shift goes with it (1 or 0). */
unsigned key_of(char text, int *shift);
/* Ctrl+V. */
bool key_paste(const struct user_event *event);
#endif
