#include "apps.h"
#include "platform.h"
#include "vm.h"
#include "page_alloc.h"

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
    enum { ICON_PAGES = (sizeof(launcher->pixels) + PAGE_SIZE - 1) / PAGE_SIZE };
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

void apps_publish(const char *id, bool directory, const struct app_launcher *launcher, bool runnable) {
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
