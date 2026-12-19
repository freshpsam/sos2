#ifndef SOS2_RUNTIME_CONSOLE_H
#define SOS2_RUNTIME_CONSOLE_H
#include <stddef.h>

/* Only Shell-built C apps attach their standard descriptors to libterminal.
 * The other SDK programs keep their own surfaces and input queues. */
extern int (*sos2_console_read)(void *, size_t);
extern int (*sos2_console_write)(const void *, size_t);
extern int sos2_console_testing;
extern int sos2_console_interactive;
void sos2_console_init(void);
#endif
