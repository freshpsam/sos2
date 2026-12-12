/* Entry for an app built in Shell. The regular SDK startup provides TLS,
 * Newlib, arguments and exit. Shell adds the app's own segments at build time. */
#include "app.h"
#include "console.h"
#include "rabbit.h"

int main(int argc, char **argv) {
#ifdef RABBIT_RUNTIME
    (void)argc;
    (void)argv;
    return rabbit_run((const void *)APP_PAYLOAD);
#else
    sos2_console_init();
    return ((int (*)(int, char **))APP_PAYLOAD)(argc, argv);
#endif
}
