#ifndef SOS2_RUNTIME_CONSOLE_H
#define SOS2_RUNTIME_CONSOLE_H
#include <stddef.h>

/* Only Shell-built C apps attach their standard descriptors to libterminal.
 * The other SDK programs keep their own surfaces and input queues. */
extern int (*sos2_console_read)(void *, size_t);
extern int (*sos2_console_write)(const void *, size_t);
extern int sos2_console_testing;
void sos2_console_init(void);

/* Keep a program's last text on the screen until a key is pressed for it.
 * Keys typed ahead, held since before or pressed within SOS2_PAUSE_US, too
 * soon to have read anything, are not. */
enum { SOS2_PAUSE_US = 500000 };
void sos2_console_pause(void);
#endif
