/* File commands for the system shell. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <sos2/terminal.h>
#include "shell.h"

/* A unique sibling keeps the final rename on the same volume and leaves
 * other files alone, even when the destination has a long name. */
bool stage_file(const char *path, char temporary[USER_PATH_MAX + 1], const void *data, size_t size) {
    const char *slash = strrchr(path, '/');
    size_t prefix = slash ? (size_t)(slash + 1 - path) : 0;
    if (prefix + sizeof(".XXXXXX") > USER_PATH_MAX + 1) return false;
    memcpy(temporary, path, prefix);
    strcpy(temporary + prefix, ".XXXXXX");
    int fd = mkstemp(temporary);
    if (fd < 0) return false;
    ssize_t n = write(fd, data, size);
    if (!close(fd) && n == (ssize_t)size) return true;
    unlink(temporary);
    return false;
}

bool save_text(const char *path, const char *text, size_t size) {
    char temporary[USER_PATH_MAX + 1];
    if (!stage_file(path, temporary, text, size)) return false;
    if (!rename(temporary, path)) return true;
    unlink(temporary);
    return false;
}

/* Leave a row for the next prompt on short displays. */
struct pager { int cols, col, rows; };

static bool output(struct pager *p, const char *text) {
    if (!p->cols) {
        int rows;
        term_size(&p->cols, &rows);
    }
    for (; *text; ++text) {
        if (*text == '\r') continue;
        if (p->col == p->cols && *text != '\n') {
            term_putchar('\n');
            ++p->rows;
            p->col = 0;
        }
        if (!p->col && p->rows >= term_visible_rows() - 1) {
            term_print("-- More (Enter or q) --");
            int key = term_getchar();
            term_putchar('\n');
            if (key == 'q' || key == TERM_KEY_ESC || key == TERM_KEY_CTRL_C) return false;
            p->rows = 0;
        }
        if (*text == '\n') {
            term_putchar('\n');
            ++p->rows;
            p->col = 0;
        } else {
            term_putchar(*text >= ' ' && *text <= '~' ? *text : ' ');
            ++p->col;
        }
    }
    return true;
}

void list_files(const char *path) {
    char folder[USER_PATH_MAX + 1];
    DIR *dir = realpath(path, folder) ? opendir(folder) : NULL;
    if (!dir) {
        term_print("Cannot list folder\n");
        return;
    }
    struct pager pager = {0};
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        char name[USER_PATH_MAX + 1], row[USER_PATH_MAX + 32];
        struct stat st;
        if (entry->d_type == DT_DIR)
            snprintf(row, sizeof(row), "       <DIR> %s/\n", entry->d_name);
        else if (snprintf(name, sizeof(name), "%s%s%s", folder, folder[1] ? "/" : "",
                          entry->d_name) < (int)sizeof(name) && !stat(name, &st))
            snprintf(row, sizeof(row), "%12lu %s\n", (unsigned long)st.st_size, entry->d_name);
        else snprintf(row, sizeof(row), "           ? %s\n", entry->d_name);
        if (!output(&pager, row)) break;
    }
    closedir(dir);
}

void show_space(const char *path) {
    struct statvfs volume;
    char name[USER_PATH_MAX + 1];
    if (!realpath(path, name) || statvfs(name[1] ? name : "/data", &volume)) {
        term_print("Cannot read volume size\n");
        return;
    }
    char line[96];
    unsigned long long block = volume.f_frsize;
    snprintf(line, sizeof(line), "%llu KiB free of %llu KiB%s\n",
             block * volume.f_bavail / 1024, block * volume.f_blocks / 1024,
             volume.f_flag & ST_RDONLY ? " (read-only)" : "");
    term_print(line);
}

void copy_file(const char *from, const char *to) {
    int src = open(from, O_RDONLY);
    if (src < 0) {
        term_print("Cannot open source\n");
        return;
    }
    int dest = open(to, O_CREAT | O_EXCL | O_WRONLY, 0666);
    if (dest < 0) {
        term_print(errno == EEXIST ? "Destination exists\n" : "Cannot create destination\n");
        close(src);
        return;
    }
    char buffer[4096];
    ssize_t n;
    while ((n = read(src, buffer, sizeof(buffer))) > 0)
        if (write(dest, buffer, (size_t)n) != n) break;
    close(src);
    if (close(dest) || n) {
        unlink(to);
        term_print("Copy failed\n");
    }
}

void move_file(const char *from, const char *to, const char *cwd) {
    char source[USER_PATH_MAX + 1];
    struct stat st;
    if (!stat(to, &st)) {
        term_print("Destination exists\n");
        return;
    }
    if (!realpath(from, source) || rename(source, to)) {
        term_print("Cannot move within this volume\n");
        return;
    }
    /* The SDK stores the current directory as a path. Follow a renamed
     * folder, including when the prompt is in one of its subfolders. */
    size_t n = strlen(source);
    if (!strncmp(cwd, source, n) && (!cwd[n] || cwd[n] == '/')) {
        if (!chdir(to) && cwd[n]) chdir(cwd + n + 1);
    }
}
