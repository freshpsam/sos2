#ifndef SOS2_SHELL_APP_H
#define SOS2_SHELL_APP_H
#include <stdbool.h>
#include <sos2.h>
#include "apps.h"

/* The SDK runtime owns the bottom of the app image. Leave enough space for
 * its BSS and stay within a direct ARM branch of its functions. */
#define APP_PAYLOAD (USER_IMAGE_BASE + 0x01000000u)

void create_app(const char *id);
bool read_project(const char *id, struct app_launcher *launcher);
void build_app(const char *id);
void delete_app(const char *id);
int link_c(const char *source, const char *output);
#endif
