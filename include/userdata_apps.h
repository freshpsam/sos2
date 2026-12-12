#ifndef SOS2_USERDATA_APPS_H
#define SOS2_USERDATA_APPS_H
#include "apps.h"
#include "vm.h"
#include "lfs.h"

/* The provisioned littlefs, available after fs_init on a persistent boot. */
lfs_t *fs_userdata(void);
bool fs_userdata_remove_tree(const char *path);
/* Translate a public /apps path to its active directory in the volume. */
bool userdata_app_path(const char *path, char *relative);
int32_t userdata_app_begin(const unsigned char *head, const char **message);
int32_t userdata_app_write(const void *data, uint32_t size);
int32_t userdata_app_finish(const char **message);
void userdata_app_cancel(void);
bool userdata_app_launch(const struct app *app, struct vm_space *space, user_ptr *entry);
#endif
