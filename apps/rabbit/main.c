/* Rabbit, the app: the prompt on the terminal (sdk/terminal), in the
 * app's /data, where its scripts are. */
#include <unistd.h>
#include "rabbit.h"
#include <sos2/terminal.h>

int main(void) {
    term_start();
    if (chdir("/data")) return 1;
    return rabbit_prompt();
}
