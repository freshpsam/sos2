#ifndef SOS2_APPS_H
#define SOS2_APPS_H
#include "runtime_files.h"
#include "user_abi.h"

#define APP_ID_MAX    15u
#define APP_NAME_MAX  12u
#define APP_ICON_SIZE 48u

/* Stored at the end of bin/program so an ordinary file copy retains
 * everything needed to check the executable. */
struct app_footer {
    uint32_t abi;
    uint8_t sha256[32];
};

/* bin/launcher starts with "program\n" and the display name followed by LF.
 * The rest is a character and LF, or 48 x 48 little-endian ARGB8888 pixels. */
struct app_launcher {
    char name[APP_NAME_MAX + 1];
    char icon; /* zero selects pixels */
    uint32_t pixels[APP_ICON_SIZE * APP_ICON_SIZE];
};

/* An app id, which names its project directory: 1..APP_ID_MAX lowercase letters,
 * digits and hyphens. */
static inline bool app_id_valid(const char *id) {
    size_t n = 0;
    for (; id[n]; ++n) {
        char c = id[n];
        if (n == APP_ID_MAX || !((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'))
            return false;
    }
    return n > 0;
}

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
/* A missing launcher means a source-only or damaged project. A missing
 * directory removes the record. */
void apps_publish(const char *id, bool directory, const struct app_launcher *launcher, bool runnable);
/* System programs, or NULL when absent from the bundle. */
const struct app *apps_update(void);
const struct app *apps_shell(void);
#endif
