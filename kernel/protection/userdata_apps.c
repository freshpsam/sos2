#include "userdata_apps.h"
#include "app_store.h"
#include "system_store.h"
#include "elf_load.h"
#include "kernel_io.h"
#include "process.h"
#include "sha256.h"

/* Each id owns two directories. One atomic littlefs attribute selects the
 * complete version. Filer resolves the id through the same launcher record.
 * All littlefs accesses run at boot or on the serialized service worker. */
enum { ACTIVE_ATTR = 2, PATH_BYTES = 40, CACHE_BYTES = 4096 };

struct version {
    struct app_package package;
    uint32_t generation;
    uint8_t digest[32], program_digest[32];
};

struct file {
    lfs_file_t handle;
    struct lfs_file_config config;
    uint32_t cache[CACHE_BYTES / 4];
};

static struct {
    struct version version;
    struct sha256 whole;
    char base[PATH_BYTES], dir[PATH_BYTES];
    unsigned position;
    uint32_t received;
    bool writing;
    uint32_t icon[APP_ICON_BYTES / 4];
} stage __attribute__((section(".cpu_private")));
static struct file writer __attribute__((section(".cpu_private")));
static struct file reader __attribute__((section(".cpu_private")));
static unsigned char chunk[CACHE_BYTES] __attribute__((section(".cpu_private")));

static void base_path(char *out, const char *id) { strcpy(stpcpy(out, "/apps/"), id); }

static void version_path(char *out, const char *base, unsigned generation) {
    strcpy(stpcpy(out, base), generation ? "/1" : "/0");
}

static int open_file(struct file *f, const char *dir, const char *leaf, int flags) {
    char path[PATH_BYTES];
    strcpy(stpcpy(stpcpy(path, dir), "/"), leaf);
    f->config = (struct lfs_file_config){.buffer = f->cache};
    return lfs_file_opencfg(fs_userdata(), &f->handle, path, flags, &f->config);
}

static bool read_at(const void *source, size_t offset, void *out, size_t size) {
    lfs_file_t *f = (lfs_file_t *)source;
    lfs_t *fs = fs_userdata();
    return (lfs_file_tell(fs, f) == (lfs_soff_t)offset ||
            lfs_file_seek(fs, f, offset, LFS_SEEK_SET) == (lfs_soff_t)offset) &&
           lfs_file_read(fs, f, out, size) == (lfs_ssize_t)size;
}

static bool read_small(const char *dir, const char *leaf, void *out, size_t size) {
    if (open_file(&reader, dir, leaf, LFS_O_RDONLY)) return false;
    lfs_t *fs = fs_userdata();
    bool ok = lfs_file_size(fs, &reader.handle) == (lfs_soff_t)size &&
              read_at(&reader.handle, 0, out, size);
    return !lfs_file_close(fs, &reader.handle) && ok;
}

static int write_small(const char *dir, const char *leaf, const void *bytes, size_t size) {
    int err = open_file(&writer, dir, leaf, LFS_O_WRONLY | LFS_O_CREAT | LFS_O_TRUNC);
    if (err) return err;
    lfs_t *fs = fs_userdata();
    int n = lfs_file_write(fs, &writer.handle, bytes, size);
    err = lfs_file_close(fs, &writer.handle);
    if (n < 0) return n;
    return (size_t)n == size ? err : LFS_ERR_IO;
}

static int read_version(const char *base, const char *id, struct version *v) {
    int size = lfs_getattr(fs_userdata(), base, ACTIVE_ATTR, v, sizeof(*v));
    if (size < 0) return size;
    if (size != sizeof(*v) || v->generation > 1 || !app_package_valid(&v->package, v->package.size) ||
        strcmp(v->package.id, id)) return LFS_ERR_CORRUPT;
    return 0;
}

static void publish(unsigned position, const struct version *v, const void *pixels) {
    uint32_t *icon;
    struct app *app = apps_store_record(position, &icon);
    const struct app_package *p = &v->package;
    if (icon != pixels) memcpy(icon, pixels, APP_ICON_BYTES);
    *app = (struct app){.icon = icon, .present = true, .stored = true,
                        .stale = p->abi != USER_ABI_VERSION, .position = position,
                        .generation = v->generation, .size = p->size, .abi = p->abi};
    strcpy(app->id, p->id);
    strcpy(app->name, p->name);
    memcpy(app->sha256, v->digest, 32);
}

void app_store_load(void) {
    lfs_t *fs = fs_userdata();
    lfs_dir_t listing;
    if (!fs || lfs_dir_open(fs, &listing, "/apps")) return;
    struct lfs_info info;
    unsigned position = 0;
    while (lfs_dir_read(fs, &listing, &info) > 0) {
        if (info.type != LFS_TYPE_DIR || !app_id_valid(info.name) || apps_find(info.name)) continue;
        struct version v;
        char base[PATH_BYTES], dir[PATH_BYTES];
        base_path(base, info.name);
        int err = read_version(base, info.name, &v);
        if (err) {
            /* A first install or uninstall interrupted before cleanup. Only
             * reclaim an uncommitted id, never one with an unreadable marker. */
            if (err == LFS_ERR_NOATTR) fs_userdata_remove_tree(base);
            continue;
        }
        version_path(dir, base, 1 - v.generation);
        fs_userdata_remove_tree(dir);
        version_path(dir, base, v.generation);
        uint32_t *icon;
        if (position == APP_LIMIT) continue;
        apps_store_record(position, &icon);
        char name[APP_NAME_MAX + 1] = {0};
        if (!read_small(dir, "name", name, strlen(v.package.name)) || strcmp(name, v.package.name) ||
            !read_small(dir, "icon", icon, APP_ICON_BYTES)) continue;
        char program[PATH_BYTES];
        strcpy(stpcpy(program, dir), "/program");
        struct lfs_info file;
        if (lfs_stat(fs, program, &file) || file.type != LFS_TYPE_REG ||
            file.size != v.package.program_size) continue;
        publish(position++, &v, icon);
    }
    lfs_dir_close(fs, &listing);
}

bool userdata_app_path(const char *path, char *relative) {
    if (!strcmp(path, "/apps")) {
        strcpy(relative, path);
        return true;
    }
    const char *id = path + sizeof("/apps/") - 1;
    unsigned n = 0;
    while (id[n] && id[n] != '/') ++n;
    if (!n || n > APP_ID_MAX) return false;
    char key[APP_ID_MAX + 1] = {0}, base[PATH_BYTES];
    memcpy(key, id, n);
    const struct app *app = apps_find(key);
    if (!app || !app->stored) return false;
    base_path(base, key);
    version_path(relative, base, app->generation);
    strcpy(relative + strlen(relative), id + n);
    return true;
}

void userdata_app_cancel(void) {
    if (stage.writing) lfs_file_close(fs_userdata(), &writer.handle);
    stage.writing = false;
    if (stage.dir[0]) {
        fs_userdata_remove_tree(stage.dir);
        /* An empty id after its first failed install. */
        if (!apps_find(stage.version.package.id)) lfs_remove(fs_userdata(), stage.base);
        stage.dir[0] = 0;
    }
}

static int32_t storage_error(int err, const char **message) {
    *message = err == LFS_ERR_NOSPC ? "Storage is full" : "App storage failed";
    return err == LFS_ERR_NOSPC ? USER_ENOSPC : USER_EIO;
}

int32_t userdata_app_begin(const unsigned char *head, const char **message) {
    lfs_t *fs = fs_userdata();
    if (!fs) {
        *message = "No SOS2 userdata volume";
        return USER_ENODEV;
    }
    struct app_package *p = &stage.version.package;
    memcpy(p, head, sizeof(*p));
    if (!app_package_valid(p, p->size) || p->abi != USER_ABI_VERSION) {
        *message = "Not an app for this system";
        return USER_EINVAL;
    }
    const struct app *app = apps_find(p->id);
    if (app && !app->stored) {
        *message = "Built into the system";
        return USER_EEXIST;
    }
    if (app && process_app_running(app)) {
        *message = "Close the app first";
        return USER_EBUSY;
    }
    unsigned position = 0;
    if (app) position = app->position;
    else {
        uint32_t *icon;
        const struct app *records[APP_LIMIT];
        while (position < APP_LIMIT && apps_store_record(position, &icon)->present) ++position;
        if (position == APP_LIMIT || apps_records(records, APP_LIMIT) >= APP_LIMIT) {
            *message = "No room for another app";
            return USER_ENOSPC;
        }
    }
    stage.position = position;
    stage.version.generation = app ? 1 - app->generation : 0;
    base_path(stage.base, p->id);
    int err = lfs_mkdir(fs, stage.base);
    if (err && err != LFS_ERR_EXIST) return storage_error(err, message);
    if (err == LFS_ERR_EXIST && !app) {
        /* A committed id can be absent from the registry if one of its
         * files failed validation at boot. Repair it via the other directory. */
        struct version previous;
        err = read_version(stage.base, p->id, &previous);
        if (!err) stage.version.generation = 1 - previous.generation;
        else if (err != LFS_ERR_NOATTR) return storage_error(err, message);
    }
    version_path(stage.dir, stage.base, stage.version.generation);
    if (!fs_userdata_remove_tree(stage.dir)) return storage_error(LFS_ERR_IO, message);
    err = lfs_mkdir(fs, stage.dir);
    if (!err) err = open_file(&writer, stage.dir, "program", LFS_O_CREAT | LFS_O_WRONLY);
    if (err) return storage_error(err, message);
    stage.writing = true;
    sha256_begin(&stage.whole);
    /* BEGIN carries the package header and the first part of its icon. */
    sha256_add(&stage.whole, head, SYSTEM_UPDATE_HEADER);
    memcpy(stage.icon, head + APP_PACKAGE_HEADER, SYSTEM_UPDATE_HEADER - APP_PACKAGE_HEADER);
    stage.received = SYSTEM_UPDATE_HEADER;
    return 0;
}

int32_t userdata_app_write(const void *bytes, uint32_t size) {
    const uint8_t *p = bytes;
    if (!stage.writing || size > stage.version.package.size - stage.received) return USER_EINVAL;
    sha256_add(&stage.whole, p, size);
    if (stage.received < APP_PROGRAM_OFFSET) {
        uint32_t n = APP_PROGRAM_OFFSET - stage.received;
        if (n > size) n = size;
        memcpy((uint8_t *)stage.icon + (stage.received - APP_PACKAGE_HEADER), p, n);
        stage.received += n;
        p += n;
        size -= n;
    }
    if (size) {
        int n = lfs_file_write(fs_userdata(), &writer.handle, p, size);
        if (n != (int)size) return n == LFS_ERR_NOSPC ? USER_ENOSPC : USER_EIO;
        stage.received += size;
    }
    return 0;
}

/* Read the committed bytes back. Installation checks the package payload,
 * launch checks the program before mapping it into a new address space. */
static bool check_program(const struct version *v, struct sha256 *payload, uint8_t digest[32]) {
    struct sha256 program;
    sha256_begin(&program);
    uint32_t size = v->package.program_size;
    if (lfs_file_size(fs_userdata(), &reader.handle) != (lfs_soff_t)size) return false;
    for (uint32_t at = 0; at < size;) {
        uint32_t n = size - at < sizeof(chunk) ? size - at : sizeof(chunk);
        if (!read_at(&reader.handle, at, chunk, n)) return false;
        if (payload) sha256_add(payload, chunk, n);
        sha256_add(&program, chunk, n);
        at += n;
        kernel_io_wait();
    }
    sha256_end(&program, digest);
    return true;
}

int32_t userdata_app_finish(const char **message) {
    struct version *v = &stage.version;
    if (!stage.writing || stage.received != v->package.size) {
        *message = "The download ended early";
        return USER_EIO;
    }
    lfs_t *fs = fs_userdata();
    int err = lfs_file_close(fs, &writer.handle);
    stage.writing = false;
    if (!err) err = write_small(stage.dir, "icon", stage.icon, APP_ICON_BYTES);
    if (!err) err = write_small(stage.dir, "name", v->package.name, strlen(v->package.name));
    if (err) return storage_error(err, message);
    char name[APP_NAME_MAX + 1] = {0};
    if (!read_small(stage.dir, "name", name, strlen(v->package.name)) ||
        strcmp(name, v->package.name) || !read_small(stage.dir, "icon", stage.icon, APP_ICON_BYTES) ||
        open_file(&reader, stage.dir, "program", LFS_O_RDONLY))
        return storage_error(LFS_ERR_IO, message);
    struct sha256 payload;
    uint8_t digest[32];
    sha256_begin(&payload);
    sha256_add(&payload, stage.icon, APP_ICON_BYTES);
    bool ok = check_program(v, &payload, v->program_digest);
    sha256_end(&payload, digest);
    bool executable = ok && elf_file_app(&reader.handle, read_at, v->package.program_size, 0, 0);
    if (lfs_file_close(fs, &reader.handle) || !ok) return storage_error(LFS_ERR_IO, message);
    if (memcmp(digest, v->package.sha256, 32)) {
        *message = "App does not match its SHA-256";
        return USER_EIO;
    }
    if (!executable) {
        *message = "Program not for this system";
        return USER_EINVAL;
    }
    const struct app *previous = apps_find(v->package.id);
    if (previous && process_app_running(previous)) {
        *message = "Close the app first";
        return USER_EBUSY;
    }
    sha256_end(&stage.whole, v->digest);
    err = lfs_setattr(fs, stage.base, ACTIVE_ATTR, v, sizeof(*v));
    if (err) return storage_error(err, message);
    stage.dir[0] = 0;
    publish(stage.position, v, stage.icon);
    char old[PATH_BYTES];
    version_path(old, stage.base, 1 - v->generation);
    fs_userdata_remove_tree(old);
    *message = "Installed; starts at next launch";
    return 0;
}

bool userdata_app_launch(const struct app *app, struct vm_space *space, user_ptr *entry) {
    if (!fs_userdata() || !app || !app->stored || app->stale) return false;
    struct version v;
    char base[PATH_BYTES], dir[PATH_BYTES];
    base_path(base, app->id);
    if (read_version(base, app->id, &v) || v.generation != app->generation ||
        memcmp(v.digest, app->sha256, 32)) return false;
    version_path(dir, base, v.generation);
    if (open_file(&reader, dir, "program", LFS_O_RDONLY)) return false;
    uint8_t digest[32];
    bool ok = check_program(&v, 0, digest) && !memcmp(digest, v.program_digest, 32) &&
              elf_file_app(&reader.handle, read_at, v.package.program_size, space, entry);
    return !lfs_file_close(fs_userdata(), &reader.handle) && ok;
}

int32_t app_store_remove(const char *id, const char **message) {
    const struct app *app = apps_find(id);
    if (!app || !app->stored) {
        *message = app ? "Built into the system" : "Not installed";
        return app ? USER_EINVAL : USER_ENOENT;
    }
    if (process_app_running(app)) {
        *message = "Close the app first";
        return USER_EBUSY;
    }
    char base[PATH_BYTES];
    base_path(base, id);
    uint32_t *icon;
    struct app *record = apps_store_record(app->position, &icon);
    record->present = false;
    int err = lfs_removeattr(fs_userdata(), base, ACTIVE_ATTR);
    if (err) {
        record->present = true;
        return storage_error(err, message);
    }
    fs_userdata_remove_tree(base); /* Boot reclaims any interrupted deletion. */
    *message = "Removed";
    return 0;
}
