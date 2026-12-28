/* Declarations as in stdio.h, but for abs. */
#include <stddef.h>
int atoi(const char *);
void free(void *);
long strtol(const char *, char **, int);
void qsort(void *, size_t, size_t, int (*)(const void *, const void *));
#define abs(n) __builtin_abs(n)
