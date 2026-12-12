/* Filer (/bin/sos2-filer): the system's file explorer and text editor, on
 * the terminal (sdk/terminal). The kernel shows this program alone the
 * whole file system (include/fs.h): /data and /tmp are the two volumes from
 * their roots, with every profile in them, and the rest is the boot files,
 * which nothing can change. One screen lists a folder: its path, its folders
 * and files, and a row of buttons. Opening a file starts the editor
 * (edit.c). */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include "filer.h"
#include <sos2/terminal.h>

enum {
    PATH = USER_PATH_MAX + 1, /* a path with its end */
    NAME = 64,                /* a typed name with its end */
    SIZE_COLS = 12,
    SPACE_COLS = 20,
};

enum action { NEW_FILE, NEW_FOLDER, RENAME, DELETE, ACTIONS, ACCEPT, CANCEL, GO_UP, OPEN };

/* The buttons, a cell apart from the row's left end; while a name is typed,
 * the two at its right end. */
static const char *const labels[ACTIONS] = {" NEW FILE ", " NEW FOLDER ", " RENAME ", " DELETE "};
static const char accept_label[] = "  OK  ", cancel_label[] = " CANCEL ";

struct entry {
    char *name;
    bool folder;
    uint32_t size;
};

static char folder[PATH] = "/";
static char capacity[64];
static struct entry *entries;
static int count, room;
/* The rows in view, which the touch keyboard changes: the path's, the
 * list's, the buttons'. */
static int cols, rows, list_rows;
static int selected = -1, top;
static const char *message;
static char message_text[96];
/* A name being typed, and what it is for. */
static const char *asking;
static char typed[NAME];

static bool join(char out[PATH], const char *name) {
    size_t length = strlen(folder), separator = length > 1;
    if (length + separator + strlen(name) >= PATH) return false;
    memcpy(out, folder, length);
    if (separator) out[length] = '/';
    strcpy(out + length + separator, name);
    return true;
}

static int by_kind_and_name(const void *a, const void *b) {
    const struct entry *x = a, *y = b;
    return x->folder != y->folder ? y->folder - x->folder : strcmp(x->name, y->name);
}

static struct entry *add_entry(const char *name, bool is_folder) {
    if (count == room) {
        int capacity = room ? room * 2 : 64;
        struct entry *more = realloc(entries, (size_t)capacity * sizeof(*entries));
        if (!more) return NULL;
        entries = more;
        room = capacity;
    }
    char *copy = strdup(name);
    if (!copy) return NULL;
    entries[count] = (struct entry){.name = copy, .folder = is_folder};
    return &entries[count++];
}

/* Return the unit separately so free and total can share a single suffix. */
static const char *space_text(char out[SPACE_COLS], uint64_t bytes) {
    static const char *const units[] = {" B", " KiB", " MiB", " GiB", " TiB"};
    unsigned unit = 0;
    uint64_t scale = 1;
    while (unit + 1 < sizeof(units) / sizeof(units[0]) && bytes >= scale * 1024) {
        scale *= 1024;
        ++unit;
    }
    unsigned tenths = (unsigned)(bytes / scale) * 10 +
                      (unsigned)(((bytes % scale) * 10 + scale / 2) / scale);
    if (tenths % 10) snprintf(out, SPACE_COLS, "%u.%u", tenths / 10, tenths % 10);
    else snprintf(out, SPACE_COLS, "%u", tenths / 10);
    return units[unit];
}

/* The root lists several filesystems. Show the main data volume there.
 * littlefs counts occupied blocks by walking the volume, so measure once
 * per folder listing, including after an edit or deletion. */
static void read_capacity(void) {
    struct statvfs volume;
    if (statvfs(folder[1] ? folder : "/data", &volume) || !volume.f_frsize) {
        strcpy(capacity, "Space unknown");
        return;
    }
    char total[SPACE_COLS], available[SPACE_COLS];
    uint64_t block = volume.f_frsize;
    const char *total_unit = space_text(total, block * volume.f_blocks);
    if ((volume.f_flag & ST_RDONLY) && !volume.f_bavail)
        snprintf(capacity, sizeof(capacity), "%s%s read-only", total, total_unit);
    else {
        const char *available_unit = space_text(available, block * volume.f_bavail);
        if (available_unit == total_unit || !volume.f_bavail) available_unit = "";
        snprintf(capacity, sizeof(capacity), "%s%s/%s%s free", available, available_unit,
                 total, total_unit);
    }
}

/* List the folder again, with the entry of this name selected if it is
 * there. */
static void read_folder(const char *select) {
    read_capacity();
    for (int i = 0; i < count; ++i) free(entries[i].name);
    count = 0;
    selected = -1;
    top = 0;
    if (folder[1] && !add_entry("..", true)) {
        message = "Out of memory";
        return;
    }
    int first_child = count;
    DIR *directory = opendir(folder);
    if (!directory) {
        message = "Cannot read this folder";
        return;
    }
    for (struct dirent *found; (found = readdir(directory));) {
        struct entry *entry = add_entry(found->d_name, found->d_type == DT_DIR);
        if (!entry) {
            message = "Out of memory";
            break;
        }
        char path[PATH];
        struct stat info;
        if (!entry->folder && join(path, entry->name) && !stat(path, &info))
            entry->size = (uint32_t)info.st_size;
    }
    closedir(directory);
    if (count - first_child > 1)
        qsort(entries + first_child, (size_t)(count - first_child), sizeof(*entries), by_kind_and_name);
    for (int i = first_child; select && i < count; ++i)
        if (!strcmp(entries[i].name, select)) selected = i;
}

/* Scrolling may leave the selection out of view; choosing brings it back. */
static void scroll_to(int row) {
    top = row > count - list_rows ? count - list_rows : row;
    if (top < 0) top = 0;
}

static void keep_in_view(void) {
    scroll_to(selected < 0 || (selected >= top && selected < top + list_rows) ? top
              : selected < top                                                ? selected
                               : selected - list_rows + 1);
}

static void measure(void) {
    int all;
    term_size(&cols, &all);
    rows = term_visible_rows();
    list_rows = rows > 2 ? rows - 2 : 1;
    keep_in_view();
}

static int button_col(int action) {
    if (action == CANCEL) return cols - (int)sizeof(cancel_label) + 1;
    if (action == ACCEPT) return button_col(CANCEL) - (int)sizeof(accept_label);
    int col = 0;
    for (int i = 0; i < action; ++i) col += (int)strlen(labels[i]) + 1;
    return col;
}

static const char *button_label(int action) {
    return action == CANCEL ? cancel_label : action == ACCEPT ? accept_label : labels[action];
}

/* The button at a cell of the buttons' row, or -1. */
static int button_at(int col) {
    for (int action = asking ? ACCEPT : 0; action < (asking ? CANCEL + 1 : ACTIONS); ++action)
        if (col >= button_col(action) &&
            col < button_col(action) + (int)strlen(button_label(action)))
            return action;
    return -1;
}

static void size_text(uint32_t size, char out[SIZE_COLS]) {
    if (size < 10000) snprintf(out, SIZE_COLS, "%u", (unsigned)size);
    else if (size < 10u << 20) snprintf(out, SIZE_COLS, "%u KiB", (unsigned)((size + 1023) >> 10));
    else snprintf(out, SIZE_COLS, "%u MiB", (unsigned)(size >> 20));
}

/* Text cut to some cells: its start, or with tail its end after "...". */
static void print_within(const char *text, int col, int row, int cells, bool tail) {
    char shown[256];
    int length = (int)strlen(text);
    if (cells >= (int)sizeof(shown)) cells = (int)sizeof(shown) - 1;
    if (cells <= 0) return;
    if (length <= cells) cells = length;
    memcpy(shown, tail ? text + length - cells : text, (size_t)cells);
    if (tail && cells < length && cells > 3) memcpy(shown, "...", 3);
    shown[cells] = 0;
    term_print_at(shown, col, row);
}

static void draw(void) {
    term_color(TERM_COLOR_BLACK, TERM_COLOR_LIGHT_GREY);
    term_clear(0);
    int path_cells = cols - 2, capacity_cells = (int)strlen(capacity);
    if (!message && path_cells >= capacity_cells + 3) {
        term_print_at(capacity, cols - 1 - capacity_cells, 0);
        path_cells -= capacity_cells + 2;
    }
    print_within(message ? message : folder, 1, 0, path_cells, !message);

    for (int row = 0; row < list_rows; ++row) {
        int index = top + row;
        const struct entry *entry = index < count ? &entries[index] : 0;
        if (index == selected) term_color(TERM_COLOR_WHITE, TERM_COLOR_DARK_GREY);
        else
            term_color(entry && entry->folder ? TERM_COLOR_WHITE : TERM_COLOR_LIGHT_GREY,
                       TERM_COLOR_BLACK);
        term_clear(1 + row);
        if (!entry) {
            if (!count && !row) term_print_at("Nothing here", 1, 1);
            continue;
        }
        char size[SIZE_COLS] = "";
        if (!entry->folder) size_text(entry->size, size);
        int name_cells = cols - 3 - (int)strlen(size) - entry->folder;
        print_within(entry->name, 1, 1 + row, name_cells, false);
        int length = (int)strlen(entry->name);
        if (entry->folder)
            term_putchar_at('/', 1 + (length < name_cells ? length : name_cells), 1 + row);
        term_print_at(size, cols - 1 - (int)strlen(size), 1 + row);
    }

    int bar = rows - 1;
    term_color(TERM_COLOR_BLACK, TERM_COLOR_LIGHT_GREY);
    term_clear(bar);
    if (asking) {
        term_print_at(asking, 1, bar);
        print_within(typed, 1 + (int)strlen(asking), bar,
                     button_col(ACCEPT) - 2 - (int)strlen(asking), true);
    }
    term_color(TERM_COLOR_WHITE, TERM_COLOR_DARK_GREY);
    for (int action = asking ? ACCEPT : 0; action < (asking ? CANCEL + 1 : ACTIONS); ++action)
        term_print_at(button_label(action), button_col(action), bar);
    term_color(TERM_COLOR_LIGHT_GREY, TERM_COLOR_BLACK);
    if (asking) term_cursor(1 + (int)(strlen(asking) + strlen(typed)), bar);
    else term_cursor(-1, -1);
}

/* Why the last file call failed, in place of a general message. */
static const char *why(const char *otherwise) {
    return errno == EROFS       ? "The boot files cannot be changed"
           : errno == ENOSPC    ? "No room left on the volume"
           : errno == ENOTEMPTY ? "The folder is not empty"
           : errno == EBUSY     ? "A volume's root stays as it is"
                                : otherwise;
}

/* Take a name from the keyboard into typed, which may hold a first value:
 * true when it is accepted. */
static bool ask(const char *label) {
    bool accepted = false;
    asking = label;
    term_touch_keyboard(1);
    for (;;) {
        draw();
        int c = term_getchar();
        size_t length = strlen(typed);
        if (c == TERM_KEY_TAP) {
            int col, row;
            term_tap(&col, &row);
            c = row != rows - 1            ? 0
                : button_at(col) == ACCEPT ? TERM_KEY_ENTER
                : button_at(col) == CANCEL ? TERM_KEY_ESC
                                           : 0;
        }
        /* A name holds printable characters but '/', and starts with no space. */
        bool fits = c >= ' ' && c <= '~' && c != '/' && (c != ' ' || length) && length + 1 < NAME;
        if (c == TERM_KEY_RESIZE) measure();
        else if (c == TERM_KEY_BACKSPACE && length) typed[length - 1] = 0;
        else if (fits) {
            typed[length] = (char)c;
            typed[length + 1] = 0;
        } else if (c == TERM_KEY_ESC || (c == TERM_KEY_ENTER && length)) {
            accepted = c == TERM_KEY_ENTER;
            break;
        }
    }
    asking = 0;
    term_touch_keyboard(0);
    return accepted;
}

static void go_up(void) {
    if (!folder[1]) return;
    char left[PATH];
    char *last = strrchr(folder, '/');
    strcpy(left, last + 1);
    last[last == folder] = 0;
    read_folder(left);
}

static bool parent_selected(void) { return selected == 0 && folder[1]; }

static void open_selected(void) {
    char path[PATH];
    if (selected < 0) {
        message = "Choose a file or folder first";
        return;
    }
    if (parent_selected()) {
        go_up();
        return;
    }
    if (!join(path, entries[selected].name)) {
        message = "The path is too long";
        return;
    }
    if (entries[selected].folder) {
        strcpy(folder, path);
        read_folder(0);
        return;
    }
    char name[PATH];
    strcpy(name, entries[selected].name);
    term_touch_keyboard(1);
    const char *problem = edit_file(path);
    term_touch_keyboard(0);
    read_folder(name);
    if (problem) message = problem;
}

/* A new file or folder, or the selected one's new name. */
static void name_it(enum action action) {
    char path[PATH], old[PATH];
    struct stat info;
    typed[0] = 0;
    if (action == RENAME) {
        if (selected < 0 || parent_selected()) {
            message = "Choose an item in this folder first";
            return;
        }
        if (strlen(entries[selected].name) >= NAME || !join(old, entries[selected].name)) {
            message = "The path is too long";
            return;
        }
        strcpy(typed, entries[selected].name);
    }
    if (!ask(action == NEW_FILE ? "New file: " : action == NEW_FOLDER ? "New folder: " : "Name: "))
        return;
    if (action == RENAME && !strcmp(typed, entries[selected].name)) return;
    if (!join(path, typed)) {
        message = "The path is too long";
        return;
    }
    if (!strcmp(typed, ".") || !strcmp(typed, "..")) {
        message = "Not a name";
        return;
    }
    if (!stat(path, &info)) {
        message = "That name is taken";
        return;
    }
    int result;
    if (action == RENAME) result = rename(old, path);
    else if (action == NEW_FOLDER) result = mkdir(path, 0755);
    else {
        result = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (result >= 0) result = close(result);
    }
    if (result) message = why(action == RENAME ? "Cannot rename it" : "Cannot create it");
    char name[NAME];
    strcpy(name, typed);
    read_folder(name);
}

/* The first DELETE asks; the second, with nothing between them, deletes. */
static void delete_selected(bool confirmed) {
    char path[PATH];
    if (selected < 0 || parent_selected()) {
        message = "Choose an item in this folder first";
        return;
    }
    if (!join(path, entries[selected].name)) {
        message = "The path is too long";
        return;
    }
    if (!confirmed) {
        snprintf(message_text, sizeof(message_text), "DELETE again removes %.60s",
                 entries[selected].name);
        message = message_text;
        return;
    }
    int index = selected;
    if (entries[selected].folder ? rmdir(path) : unlink(path)) {
        message = why("Cannot delete it");
        return;
    }
    read_folder(0);
    if (count) selected = index < count ? index : count - 1;
}

static void act(int action, bool repeated) {
    if (action == GO_UP) go_up();
    else if (action == OPEN) open_selected();
    else if (action == DELETE) delete_selected(repeated);
    else if (action >= 0) name_it((enum action)action);
}

int main(void) {
    term_start();
    term_gestures(1);
    term_touch_keyboard(0);
    if (chdir("/") || !getcwd(folder, sizeof(folder))) strcpy(folder, "/");
    read_folder(0);
    measure();
    for (int last = -1;;) {
        draw();
        int c = term_getchar(), action = -1;
        if (c == TERM_KEY_RESIZE) {
            measure();
            continue;
        }
        message = 0;
        if (c == TERM_KEY_TAP) {
            int col, row;
            term_tap(&col, &row);
            int index = top + row - 1;
            if (row == rows - 1) action = button_at(col);
            else if (row >= 1 && index < count) {
                if (index == selected) action = OPEN;
                else selected = index;
            }
        } else if (c == TERM_KEY_SCROLL_UP) scroll_to(top - 1);
        else if (c == TERM_KEY_SCROLL_DOWN) scroll_to(top + 1);
        else if (c == TERM_KEY_ENTER || c == TERM_KEY_RIGHT) action = OPEN;
        else if (c == TERM_KEY_BACKSPACE || c == TERM_KEY_LEFT) action = GO_UP;
        else if (c == TERM_KEY_DELETE) action = DELETE;
        else if (count && c >= TERM_KEY_UP && c <= TERM_KEY_PGDN && c != TERM_KEY_LEFT &&
                 c != TERM_KEY_RIGHT) {
            int step = c == TERM_KEY_UP     ? -1
                       : c == TERM_KEY_DOWN ? 1
                       : c == TERM_KEY_PGUP ? -list_rows
                                            : list_rows;
            selected = c == TERM_KEY_HOME  ? 0
                       : c == TERM_KEY_END ? count - 1
                       : selected < 0      ? 0
                                           : selected + step;
            if (selected < 0) selected = 0;
            if (selected >= count) selected = count - 1;
            keep_in_view();
        }
        act(action, last == DELETE && action == DELETE);
        if (action >= 0) keep_in_view();
        last = action;
    }
}
