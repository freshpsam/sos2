#ifndef SOS2_BOOT_ARGUMENTS_H
#define SOS2_BOOT_ARGUMENTS_H
#include <stdbool.h>
#include <stddef.h>

/* SOS2's own arguments on a loader's command line, its sos2.* tokens, in
 * order, wherever the loader put the image's: lk2nd starts its bootargs with
 * it, the tablet's LK ends a long one with it. The kernel reads nothing else
 * there. False if they do not all fit in out: booting without one that did
 * not would run the system other than asked. */
bool boot_arguments_own(char *out, size_t size, const char *line);
/* How many of the arguments start with key (such as "sos2.jsc="), and the
 * last one's value, with its length. */
unsigned boot_argument_count(const char *args, const char *key, const char **value,
                             size_t *length);
/* The value of the one argument that starts with key, or 0 without one; a
 * second stops the kernel, as nothing could tell which was meant. */
const char *boot_argument(const char *args, const char *key, size_t *length);
/* That value copied into out, size bytes with its NUL: false without one; one
 * that does not fit stops the kernel. */
bool boot_argument_copy(const char *args, const char *key, char *out, size_t size);
/* Whether the one sos2.storage= names the installed system's storage. */
bool boot_storage_installed(const char *args);
#endif
