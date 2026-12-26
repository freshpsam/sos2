#ifndef SOS2_APPS_H
#define SOS2_APPS_H
#include "boot/runtime_files.h"
#include "memory/vm.h"
#include <sos2/app_files.h>

/* Processes keep stable pointers to their project while running. */
struct app {
    struct app *next;
    const struct runtime_file *program; /* system programs only */
    char id[APP_ID_MAX + 1], name[APP_NAME_MAX + 1], icon;
    bool system, runnable, changed;
    uint32_t *pixels;
};

void apps_init(void);
unsigned apps_count(void);
unsigned apps_held_pages(void);
const struct app *app_at(unsigned index);
struct app *apps_find(const char *id);
/* The projects of the data volume, after fs_init: all, and one as its files
 * change (path) or its process ends. */
void apps_load(void);
void app_changed(const char *path);
void app_closed(const struct app *app);
bool app_launch(const struct app *app, const struct user_run_request *test, struct vm_space *space,
                user_ptr *entry);
/* The owning Shell exited before collecting its test. */
struct fs_space;
void app_discard(struct fs_space *files, const struct user_run_request *test);
/* System programs, or NULL when absent from the bundle. */
const struct app *apps_update(void);
const struct app *apps_shell(void);
#endif
