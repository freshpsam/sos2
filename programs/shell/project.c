/* Project management in Shell. The directory name is the app id. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sos2/system.h>
#include <sos2/terminal.h>
#include "app.h"
#include "shell.h"

static bool valid_id(const char *id) {
    if (app_id_valid(id)) return true;
    term_print("Use 1-15 lowercase letters, digits or hyphens\n");
    return false;
}

static bool write_new(const char *path, const char *text) {
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0666);
    if (fd < 0) return false;
    size_t size = strlen(text);
    ssize_t n = write(fd, text, size);
    if (!close(fd) && n == (ssize_t)size) return true;
    unlink(path);
    return false;
}

bool create_app(const char *id) {
    if (!valid_id(id)) return false;
    char root[32], path[64], manifest[128];
    snprintf(root, sizeof(root), "/apps/%s", id);
    if (mkdir(root, 0755)) {
        term_print(errno == EEXIST ? "Project exists\n" : "Cannot create project\n");
        return false;
    }
    const char *dirs[] = {"bin", "data", "src"};
    unsigned made = 0;
    for (; made < sizeof(dirs) / sizeof(*dirs); ++made) {
        snprintf(path, sizeof(path), "%s/%s", root, dirs[made]);
        if (mkdir(path, 0755)) goto error;
    }
    snprintf(manifest, sizeof(manifest),
             "{\n  \"name\": \"%.12s\",\n  \"icon\": \"%c\"\n}\n", id, id[0]);
    snprintf(path, sizeof(path), "%s/src/app.json", root);
    if (!write_new(path, manifest)) goto error;
    term_print("Created ");
    term_print(root);
    term_print("\nAdd src/main.c or src/main.ra2\n");
    return true;
error:
    while (made) {
        snprintf(path, sizeof(path), "%s/%s", root, dirs[--made]);
        rmdir(path);
    }
    rmdir(root);
    term_print("Cannot save project\n");
    return false;
}

bool read_project(const char *id, struct app_launcher *launcher, struct build_log *log) {
    if (!valid_id(id)) return false;
    char path[64], text[APP_MANIFEST_MAX + 1];
    snprintf(path, sizeof(path), "/apps/%s/src/app.json", id);
    FILE *file = fopen(path, "r");
    if (!file) {
        build_print(log, "Cannot read src/app.json\n");
        return false;
    }
    size_t n = fread(text, 1, sizeof(text), file);
    bool complete = !ferror(file) && n < sizeof(text) && !memchr(text, 0, n);
    fclose(file);
    if (complete) text[n] = 0;
    if (!complete || !app_manifest_parse(text, launcher)) {
        build_print(log, "Check name and icon in src/app.json\n");
        return false;
    }
    return true;
}

/* Reopen the directory after each removal. This works with both littlefs
 * and RAM directory cursors and bounds the number of open descriptors. */
static bool empty_folder(char path[USER_PATH_MAX + 1]) {
    size_t length = strlen(path);
    for (;;) {
        DIR *dir = opendir(path);
        if (!dir) return errno == ENOENT;
        errno = 0;
        struct dirent *item;
        while ((item = readdir(dir)) &&
               (!strcmp(item->d_name, ".") || !strcmp(item->d_name, ".."))) { }
        if (!item) {
            int error = errno;
            closedir(dir);
            return !error;
        }
        bool folder = item->d_type == DT_DIR;
        size_t available = USER_PATH_MAX + 1 - length;
        int n = snprintf(path + length, available, "/%s", item->d_name);
        closedir(dir);
        if (n < 0 || (size_t)n >= available) return false;
        if (folder ? (!empty_folder(path) || rmdir(path)) : unlink(path)) return false;
        path[length] = 0;
    }
}

void delete_app(const char *id) {
    if (!valid_id(id)) return;
    char path[USER_PATH_MAX + 1], cwd[USER_PATH_MAX + 1];
    snprintf(path, sizeof(path), "/apps/%s", id);
    size_t root = strlen(path);
    if (getcwd(cwd, sizeof(cwd)) && !strncmp(cwd, path, root) && (!cwd[root] || cwd[root] == '/')) {
        if (chdir(SHELL_HOME)) chdir("/apps");
    }
    if (!empty_folder(path) || rmdir(path)) {
        term_print("Cannot delete project\n");
        return;
    }
    term_print("Deleted ");
    term_print(id);
    term_putchar('\n');
}
