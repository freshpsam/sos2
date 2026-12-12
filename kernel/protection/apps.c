#include "apps.h"
#include "app_store.h"
#include "platform.h"
#include "user_abi.h"

/* Built-in apps first, then one record per app store position. Records
 * never move: processes and the launcher keep pointers to them. */
static struct app records[2 * APP_LIMIT];
static uint32_t store_icons[APP_LIMIT][APP_ICON_SIZE * APP_ICON_SIZE];
/* The system's updater and Filer, which no launcher lists. */
static struct app updater, filer;

void apps_init(void) {
    memset(records, 0, sizeof(records));
    updater = (struct app){.id = "updater", .name = "Updater", .system = true};
    updater.program = runtime_file_find("/bin/sos2-updater");
    updater.present = updater.program != 0;
    filer = (struct app){.id = "filer", .name = "Filer", .system = true};
    filer.program = runtime_file_find("/bin/sos2-filer");
    filer.present = filer.program != 0;
    unsigned count = 0;
    for (unsigned i = 0; i < runtime_files_count() && count < APP_LIMIT; ++i) {
        const struct runtime_file *file = runtime_file_at(i);
        if (file->size != sizeof(struct app_launcher) ||
            file->offset % _Alignof(struct app_launcher)) continue;
        const struct app_launcher *launcher = runtime_file_data(file);
        const struct app_package *p = &launcher->package;
        if (!app_package_valid(p, p->size) || p->abi != USER_ABI_VERSION) continue;
        char path[sizeof("/apps//launcher") + APP_ID_MAX];
        char *leaf = stpcpy(stpcpy(path, "/apps/"), p->id);
        strcpy(leaf, "/launcher");
        if (strcmp(file->name, path)) continue;
        strcpy(leaf, "/program");
        const struct runtime_file *program = runtime_file_find(path);
        if (!program || program->size != p->program_size) continue;
        struct app *app = &records[count++];
        strcpy(app->id, p->id);
        strcpy(app->name, p->name);
        app->program = program;
        app->icon = launcher->icon;
        app->present = true;
    }
}

static bool shown(const struct app *app) { return app->present && !app->stale; }

unsigned apps_count(void) {
    unsigned n = 0;
    for (unsigned i = 0; i < 2 * APP_LIMIT && n < APP_LIMIT; ++i)
        if (shown(&records[i])) ++n;
    return n;
}

const struct app *app_at(unsigned index) {
    if (index >= APP_LIMIT) return 0;
    for (unsigned i = 0, n = 0; i < 2 * APP_LIMIT; ++i)
        if (shown(&records[i]) && n++ == index) return &records[i];
    return 0;
}

unsigned apps_records(const struct app **out, unsigned capacity) {
    unsigned n = 0;
    for (unsigned i = 0; i < 2 * APP_LIMIT && n < capacity; ++i)
        if (records[i].present) out[n++] = &records[i];
    return n;
}

const struct app *apps_find(const char *id) {
    for (unsigned i = 0; i < 2 * APP_LIMIT; ++i)
        if (records[i].present && !strcmp(records[i].id, id)) return &records[i];
    return 0;
}

const struct app *apps_updater(void) { return updater.present ? &updater : 0; }

const struct app *apps_filer(void) { return filer.present ? &filer : 0; }

struct app *apps_store_record(unsigned position, uint32_t **icon) {
    if (position >= APP_LIMIT) return 0;
    *icon = store_icons[position];
    return &records[APP_LIMIT + position];
}
