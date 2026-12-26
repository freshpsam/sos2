/* The kernel's own byte and string functions (kernel/libc/string.c), and those
 * that only the vendored libraries' unused helpers name. */
#include "platform.h"
int strncmp(const char *, const char *, size_t);
char *strstr(const char *, const char *);
char *strrchr(const char *, int);
char *strdup(const char *);
