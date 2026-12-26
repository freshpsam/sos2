#include "apps.h"
#include "platform.h"
#include "memory/page_alloc.h"
#include "process/elf_load.h"
#include "process/kernel_io.h"
#include "process/process.h"
#include "storage/fs.h"
#include "system/sha256.h"
#include "lfs.h"
#include "page_host.h"

/* Sorted, stable records. Recycle slots on project removal.
 * Only visible tiles get painted. */
static struct app *projects, *unused;
static unsigned count, pages;
static struct app update = {.id = "update", .name = "Update", .system = true};
static struct app shell = {.id = "shell", .name = "Shell", .system = true};

void apps_init(void) {
    update.program = runtime_file_find("/bin/update");
    shell.program = runtime_file_find("/bin/shell");
}

const struct app *apps_update(void) { return update.program ? &update : 0; }
const struct app *apps_shell(void) { return shell.program ? &shell : 0; }
unsigned apps_count(void) { return count; }
unsigned apps_held_pages(void) { return pages; }

const struct app *app_at(unsigned index) {
    struct app *p = projects;
    while (index && p) {
        --index;
        p = p->next;
    }
    return p;
}

static struct app **position(const char *id) {
    struct app **p = &projects;
    while (*p && strcmp((*p)->id, id) < 0) p = &(*p)->next;
    return p;
}

struct app *apps_find(const char *id) {
    struct app *p = *position(id);
    return p && !strcmp(p->id, id) ? p : 0;
}

/* Only runnable apps with pixel art need extra pages. Keep the character
 * available if the page pool cannot supply them. */
static void set_picture(struct app *app, const struct app_launcher *launcher) {
    enum { ICON_PAGES = PAGES(sizeof(launcher->pixels)) };
    if (launcher && !launcher->icon) {
        if (!app->pixels) {
            app->pixels = vm_cpu_alloc(ICON_PAGES);
            if (!app->pixels) return;
            pages += ICON_PAGES;
        }
        memcpy(app->pixels, launcher->pixels, sizeof(launcher->pixels));
    } else if (app->pixels) {
        vm_cpu_free(app->pixels, ICON_PAGES);
        app->pixels = 0;
        pages -= ICON_PAGES;
    }
}

/* A missing launcher means a source-only or damaged project. A missing
 * directory removes the record. */
static void publish(const char *id, bool directory, const struct app_launcher *launcher,
                    bool runnable) {
    struct app **link = position(id);
    struct app *p = *link;
    bool exists = p && !strcmp(p->id, id);
    if (!directory) {
        if (exists) {
            set_picture(p, 0);
            *link = p->next;
            p->next = unused;
            unused = p;
            --count;
        }
        return;
    }
    if (!exists) {
        if (!unused) {
            struct app *block = vm_cpu_alloc(1);
            if (!block) return;
            ++pages;
            for (unsigned i = 0; i < PAGE_SIZE / sizeof(*block); ++i) {
                block[i].next = unused;
                unused = &block[i];
            }
        }
        p = unused;
        unused = p->next;
        *p = (struct app){.next = *link};
        strcpy(p->id, id);
        *link = p;
        ++count;
    }
    const char *name = launcher ? launcher->name : id;
    size_t n = strlen(name);
    if (n > APP_NAME_MAX) n = APP_NAME_MAX;
    memcpy(p->name, name, n);
    p->name[n] = 0;
    p->icon = launcher && launcher->icon ? launcher->icon : id[0];
    set_picture(p, runnable ? launcher : 0);
    p->runnable = runnable;
    p->changed = false;
}

/* The boot scan and file notifications run on the serialized I/O worker.
 * Keep the launcher's pixels off the kernel stack. */
enum { PATH_BYTES = sizeof("/apps//bin/launcher") + APP_ID_MAX };
static struct {
    lfs_file_t file;
    struct lfs_file_config config;
    uint32_t cache[1024];
    unsigned char chunk[4096];
    struct app_launcher label;
} io CPU_PRIVATE;

static bool open_file(const char *path) {
    io.config = (struct lfs_file_config){.buffer = io.cache};
    return !lfs_file_opencfg(fs_userdata(), &io.file, path, LFS_O_RDONLY, &io.config);
}

static bool read_at(const void *source, size_t offset, void *out, size_t size) {
    lfs_file_t *file = (lfs_file_t *)source;
    lfs_t *fs = fs_userdata();
    return (lfs_file_tell(fs, file) == (lfs_soff_t)offset ||
            lfs_file_seek(fs, file, offset, LFS_SEEK_SET) == (lfs_soff_t)offset) &&
           lfs_file_read(fs, file, out, size) == (lfs_ssize_t)size;
}

static bool launcher(const char *path, struct app_launcher *out) {
    lfs_t *fs = fs_userdata();
    if (!open_file(path)) return false;
    char text[sizeof("program\n\nX\n") + APP_NAME_MAX];
    const int pixel_bytes = sizeof(out->pixels);
    int n = lfs_file_size(fs, &io.file);
    bool picture = n >= pixel_bytes;
    if (picture) n -= pixel_bytes;
    bool ok = n >= 10 && n < (int)sizeof(text) && lfs_file_read(fs, &io.file, text, n) == n;
    if (ok && picture) ok = lfs_file_read(fs, &io.file, out->pixels, pixel_bytes) == pixel_bytes;
    if (lfs_file_close(fs, &io.file) || !ok || memcmp(text, "program\n", 8)) return false;
    out->icon = 0;
    if (!picture) {
        if (text[n - 1] == '\n') --n;
        if (n < 11 || text[n - 1] < '!' || text[n - 1] > '~') return false;
        out->icon = text[--n];
    }
    if (text[n - 1] != '\n') return false;
    unsigned length = (unsigned)n - 9;
    if (length > APP_NAME_MAX) return false;
    for (unsigned i = 0; i < length; ++i)
        if (text[8 + i] < ' ' || text[8 + i] > '~') return false;
    memcpy(out->name, text + 8, length);
    out->name[length] = 0;
    return true;
}

static void program_path(char path[PATH_BYTES], const char *id,
                         const struct user_run_request *test) {
    char *file = stpcpy(stpcpy(stpcpy(path, "/apps/"), id), "/bin/");
    strcpy(file, test ? test->file : "program");
}

static bool load(const char *id, const struct user_run_request *test,
                 struct vm_space *space, user_ptr *entry) {
    char path[PATH_BYTES];
    program_path(path, id, test);
    lfs_t *fs = fs_userdata();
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
         (!test || !memcmp(digest, test->sha256, sizeof(digest))) &&
         elf_load(space, &io.file, read_at, size, ELF_APP, entry);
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
    bool directory = !lfs_stat(fs_userdata(), path, &info) && info.type == LFS_TYPE_DIR;
    strcpy(end, "/bin/launcher");
    bool named = directory && launcher(path, &io.label);
    bool runnable = named && load(id, 0, 0, 0);
    /* File reads can yield to a tap on the old icon. */
    if (defer_refresh(app)) return;
    publish(id, directory, named ? &io.label : 0, runnable);
}

void apps_load(void) {
    lfs_t *fs = fs_userdata();
    lfs_dir_t listing;
    if (!fs || lfs_dir_open(fs, &listing, "/apps")) return;
    struct lfs_info info;
    while (lfs_dir_read(fs, &listing, &info) > 0)
        if (info.type == LFS_TYPE_DIR && app_id_valid(info.name)) refresh(info.name);
    lfs_dir_close(fs, &listing);
}

void app_closed(const struct app *app) {
    refresh(app->id);
    page_host_redraw();
}

void app_changed(const char *path) {
    char id[APP_ID_MAX + 1];
    const char *part = fs_project(path, id);
    if (!part || (*part && strcmp(part, "/bin") && strcmp(part, "/bin/program") &&
                  strcmp(part, "/bin/launcher")))
        return;
    refresh(id);
    page_host_redraw();
}

bool app_launch(const struct app *app, const struct user_run_request *test, struct vm_space *space,
                user_ptr *entry) {
    return app && !app->system && (test || app->runnable) && load(app->id, test, space, entry);
}

void app_discard(struct fs_space *files, const struct user_run_request *test) {
    /* Another Shell could have replaced the temporary file. Check the
     * digest again on the serialized I/O worker before removing it. */
    if (!load(test->id, test, 0, 0)) return;
    char path[PATH_BYTES];
    program_path(path, test->id, test);
    (void)fs_call(files, 0, SYS_PATH_REMOVE, (user_ptr)path, strlen(path), 0, 0);
}
