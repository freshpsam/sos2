/* Declarations for the vendored libraries' unused helpers, which the linker
 * drops: the kernel has no files and no formatter. */
#include <stdarg.h>
#include <stddef.h>
typedef struct sos2_no_file FILE;
int snprintf(char *, size_t, const char *, ...);
int vsnprintf(char *, size_t, const char *, va_list);
