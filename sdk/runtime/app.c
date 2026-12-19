/* Entry for an app built in Shell. The regular SDK startup provides TLS,
 * Newlib, arguments and exit. Shell adds the app's own segments at build time. */
#include "app.h"
#include "console.h"
#include "rabbit2.h"
#include <sos2/system.h>

#if !defined(RABBIT2_RUNTIME) && defined(__x86_64__)
/* TinyCC calls these for unsigned 64-bit conversions, which x86-64 libgcc omits. */
float __floatundisf(unsigned long long a) { return (float)a; }
double __floatundidf(unsigned long long a) { return (double)a; }
long double __floatundixf(unsigned long long a) { return (long double)a; }
#endif

int main(int argc, char **argv) {
    sos2_console_testing = sos2_app_run(USER_RUN_TESTING, NULL) == 1;
    sos2_console_interactive = sos2_console_testing && sos2_app_run(USER_RUN_INTERACTIVE, NULL) == 1;
#ifdef RABBIT2_RUNTIME
    (void)argc;
    (void)argv;
    return rabbit2_run((const void *)APP_PAYLOAD);
#else
    sos2_console_init();
    return ((int (*)(int, char **))APP_PAYLOAD)(argc, argv);
#endif
}
