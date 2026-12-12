#ifndef RABBIT_H
#define RABBIT_H
#include <stddef.h>

/* Shell confines the prompt's file access to its working directory. */
int rabbit_prompt(const char *directory);
/* Build a snapshot of a script and its imports without executing it. */
void *rabbit_build(const char *path, size_t *size);
int rabbit_run(const void *image);
#endif
