#include "userdata_apps.h"
#include "elf_load.h"
#include "kernel_io.h"
#include "page_host.h"
#include "process.h"
#include "sha256.h"

/* The boot scan and file notifications run on the serialized I/O worker.
 * The launcher's three lines name the executable, display name and glyph.
 * No littlefs attributes are needed to copy a working pair. */
enum { PATH_BYTES = sizeof("/apps//bin/launcher") + APP_ID_MAX };
static struct {
    lfs_file_t file;
    struct lfs_file_config config;
    uint32_t cache[1024];
    unsigned char chunk[4096];
} io __attribute__((section(".cpu_private")));

static bool open_file(const char *path) {
    io.config = (struct lfs_file_config){.buffer = io.cache};
    return !lfs_file_opencfg(fs_app_volume(), &io.file, path, LFS_O_RDONLY, &io.config);
}

static bool read_at(const void *source, size_t offset, void *out, size_t size) {
    lfs_file_t *file = (lfs_file_t *)source;
    lfs_t *fs = fs_app_volume();
    return (lfs_file_tell(fs, file) == (lfs_soff_t)offset ||
            lfs_file_seek(fs, file, offset, LFS_SEEK_SET) == (lfs_soff_t)offset) &&
           lfs_file_read(fs, file, out, size) == (lfs_ssize_t)size;
}

static bool launcher(const char *path, struct app_launcher *out) {
    lfs_t *fs = fs_app_volume();
    if (!open_file(path)) return false;
    char text[sizeof("program\n\nX\n") + APP_NAME_MAX];
    int n = lfs_file_read(fs, &io.file, text, sizeof(text));
    if (lfs_file_close(fs, &io.file) || n < 11 || n >= (int)sizeof(text) ||
        memcmp(text, "program\n", 8)) return false;
    if (text[n - 1] == '\n') --n;
    if (n < 11 || text[n - 2] != '\n' || text[n - 1] < '!' || text[n - 1] > '~') return false;
    unsigned length = (unsigned)n - 10;
    if (length > APP_NAME_MAX) return false;
    for (unsigned i = 0; i < length; ++i)
        if (text[8 + i] < ' ' || text[8 + i] > '~') return false;
    memcpy(out->name, text + 8, length);
    out->name[length] = 0;
    out->icon = text[n - 1];
    return true;
}

static bool load(const char *id, struct vm_space *space, user_ptr *entry) {
    char path[PATH_BYTES];
    strcpy(stpcpy(stpcpy(path, "/apps/"), id), "/bin/program");
    lfs_t *fs = fs_app_volume();
    if (!open_file(path)) return false;
    struct app_footer footer;
    lfs_soff_t bytes = lfs_file_size(fs, &io.file);
    uint32_t size = bytes > (int)sizeof(footer) ? (uint32_t)bytes - sizeof(footer) : 0;
    bool ok = size && size <= USER_IMAGE_END - USER_IMAGE_BASE &&
              read_at(&io.file, size, &footer, sizeof(footer)) && footer.abi == USER_ABI_VERSION;
    uint8_t digest[32];
    struct sha256 hash;
    sha256_begin(&hash);
    for (uint32_t at = 0; ok && at < size;) {
        uint32_t n = size - at;
        if (n > sizeof(io.chunk)) n = sizeof(io.chunk);
        ok = read_at(&io.file, at, io.chunk, n);
        if (ok) sha256_add(&hash, io.chunk, n);
        at += n;
        kernel_io_wait();
    }
    sha256_end(&hash, digest);
    ok = ok && !memcmp(digest, footer.sha256, sizeof(digest)) &&
         elf_file_app(&io.file, read_at, size, space, entry);
    return !lfs_file_close(fs, &io.file) && ok;
}

/* The dock must still let the user return to the running instance.
 * It keeps its original identity until the process closes. */
static bool defer_refresh(struct app *app) {
    if (!app || !process_app_running(app)) return false;
    app->changed = true;
    return true;
}

static void refresh(const char *id) {
    struct app *app = apps_find(id);
    if (defer_refresh(app)) return;
    char path[PATH_BYTES];
    char *end = stpcpy(stpcpy(path, "/apps/"), id);
    struct lfs_info info;
    bool directory = !lfs_stat(fs_app_volume(), path, &info) && info.type == LFS_TYPE_DIR;
    strcpy(end, "/bin/launcher");
    struct app_launcher label;
    bool named = directory && launcher(path, &label);
    bool runnable = named && load(id, 0, 0);
    /* File reads can yield to a tap on the old icon. */
    if (defer_refresh(app)) return;
    apps_publish(id, directory, named ? &label : 0, runnable);
}

void userdata_apps_load(void) {
    lfs_t *fs = fs_app_volume();
    lfs_dir_t listing;
    if (!fs || lfs_dir_open(fs, &listing, "/apps")) return;
    struct lfs_info info;
    while (lfs_dir_read(fs, &listing, &info) > 0)
        if (info.type == LFS_TYPE_DIR && app_id_valid(info.name)) refresh(info.name);
    lfs_dir_close(fs, &listing);
}

void userdata_app_closed(const struct app *app) {
    refresh(app->id);
    page_host_redraw();
}

void userdata_app_changed(const char *path) {
    if (strlen(path) < 7 || memcmp(path, "/apps/", 6)) return;
    const char *start = path + 6, *end = strchr(start, '/');
    if (end && strcmp(end, "/bin") && strcmp(end, "/bin/program") && strcmp(end, "/bin/launcher"))
        return;
    size_t length = end ? (size_t)(end - start) : strlen(start);
    if (length > APP_ID_MAX) return;
    char id[APP_ID_MAX + 1] = {0};
    memcpy(id, start, length);
    if (!app_id_valid(id)) return;
    refresh(id);
    page_host_redraw();
}

bool userdata_app_launch(const struct app *app, struct vm_space *space, user_ptr *entry) {
    return app && !app->system && app->runnable && load(app->id, space, entry);
}
