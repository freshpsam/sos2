#ifndef SOS2_USERDATA_APPS_H
#define SOS2_USERDATA_APPS_H
#include "apps.h"
#include "vm.h"
#include "lfs.h"

/* The provisioned littlefs, available after fs_init on a persistent boot. */
lfs_t *fs_userdata(void);
/* Shell can also build apps on a session's temporary littlefs. */
lfs_t *fs_app_volume(void);
void userdata_apps_load(void);
void userdata_app_changed(const char *path);
void userdata_app_closed(const struct app *app);
bool userdata_app_launch(const struct app *app, const struct user_run_request *test,
                         struct vm_space *space, user_ptr *entry);
/* The owning Shell exited before collecting its test. */
struct fs_space;
void userdata_app_discard(struct fs_space *files, const struct user_run_request *test);
#endif
