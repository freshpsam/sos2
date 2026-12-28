#ifndef SOS2_RABBIT2_H
#define SOS2_RABBIT2_H
#include <stddef.h>

/* Interactive Rabbit2 terminal prompt confined to Shell's working directory. */
int rabbit2_prompt(const char *directory);

/* Compile main_path (and its imports) and pack optional assets_dir into an R2BG
 * image. Returns a malloc'd buffer and its byte length, or NULL on error. */
void *rabbit2_build(const char *main_path, const char *assets_dir, size_t *size,
                    char *err_buf, size_t err_cap);

/* Run a built Rabbit2 app image mapped at APP_PAYLOAD. */
int rabbit2_run(const void *image);

#endif
