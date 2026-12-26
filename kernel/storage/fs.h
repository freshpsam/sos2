#ifndef SOS2_FS_H
#define SOS2_FS_H
#include "memory/vm.h"

/* System files live in /data/<program>, app files in /apps/<id>/data.
 * Shell and the file server see all persistent files. Each process has
 * its own anonymous RAM directory at /tmp. The file server has none. */
struct fs_handle {
    uint32_t kind, flags;
    uint32_t position; /* a directory of boot files: its next entry */
    void *object;
    char path[USER_PATH_MAX + 1];
};
struct fs_pool; /* Per-process open-file tables, allocated by fs_space_init. */
#define FS_ROOT_MAX 32u

struct fs_space {
    char data[FS_ROOT_MAX];
    unsigned tmp, scratch; /* test processes mount a second RAM tree at /data */
    enum { FS_PRIVATE, FS_BROWSER, FS_SHELL, FS_UPDATE, FS_SERVER } view;
    struct fs_pool *pool;
    struct fs_handle handles[USER_FILE_HANDLE_MAX];
};

void fs_init(const struct platform_devices *devices);
bool fs_persistent_ready(void);
/* A RAM session: private /data and settings live only in RAM. Booted with
 * sos2.storage=ram, no data disk is initialized, read, written or flushed; an
 * installed phone's boot and cache regions (storage.h) are separate. An
 * installed system (sos2.storage=installed) whose data volume is unavailable
 * runs as one too. */
bool fs_session_only(void);

/* Desktop-only settings. Call on the serialized I/O worker; never a user path. */
enum fs_setting {
    FS_SETTING_WIFI, FS_SETTING_CLOCK, FS_SETTING_BATTERY, FS_SETTING_COUNT
};

/* Returns the byte count, USER_ENOENT for a missing record, or USER_EFBIG
 * when the stored record exceeds capacity. */
int32_t fs_settings_read(enum fs_setting, void *, unsigned capacity);
int32_t fs_settings_write(enum fs_setting, const void *, unsigned size);
/* NULL is the file server. Only processes get a private /tmp. */
bool fs_space_init(struct fs_space *space, const char *name, bool app, bool testing);
/* Also releases the process's SYS_PATH_LOCK locks. */
void fs_space_close(struct fs_space *space);
/* A file system call (SYS_FILE_*, SYS_PATH_* or SYS_VOLUME_INFO). vm: the
 * process's memory; NULL for the kernel's own calls (the file server,
 * kernel/remote/file_server.h), whose pointers are kernel addresses. */
int32_t fs_call(struct fs_space *files, struct vm_space *vm, uint32_t number, user_ptr a,
                user_ptr b, user_ptr c, user_ptr d);
/* The pages the space's open files hold (each littlefs file's cache). */
unsigned fs_space_held_pages(const struct fs_space *space);
/* A writable path in the full filesystem view. */
bool fs_volume_path(const char *path);
/* Split /apps/<id>[/...] at the project boundary: NULL for another path. The
 * suffix includes its leading slash, or is empty for the project directory
 * itself. */
const char *fs_project(const char *path, char *id);
/* The data volume's littlefs, or a session's in RAM; NULL without either. */
struct lfs *fs_userdata(void);
#endif
