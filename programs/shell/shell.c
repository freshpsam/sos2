/* /bin/shell. Commands share a working directory. Shell has the
 * full persistent filesystem view and a private temporary directory. */
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sos2/terminal.h>
#include "rabbit.h"
#include "shell.h"
#include "app.h"

static void help(void) {
    enum { GROUPS = 4 };
    static const char *const lines[][GROUPS] = {
        {"FOLDERS",   "FILES",      "APPS",      "SHELL"},
        {"pwd",       "edit FILE",  "create ID", "rabbit"},
        {"ls [DIR]",  "cp FROM TO", "build ID",  "help"},
        {"cd [DIR]",  "mv FROM TO", "delete ID", "quit"},
        {"mkdir DIR", "rm FILE"},
        {"rmdir DIR"},
        {"df [PATH]"},
    };
    int cols, rows;
    term_size(&cols, &rows);
    term_putchar('\n');
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); ++i) {
        term_color(i ? TERM_COLOR_LIGHT_GREY : TERM_COLOR_WHITE, TERM_COLOR_BLACK);
        int col = 0;
        for (int j = 0; j < GROUPS && lines[i][j]; ++j) {
            const char *text = lines[i][j];
            while (col < 1 + j * cols / GROUPS) {
                term_putchar(' ');
                ++col;
            }
            term_print(text);
            col += strlen(text);
        }
        term_putchar('\n');
    }
    term_putchar('\n');
}

static void edit(const char *name) {
    int fd = open(name, O_CREAT | O_EXCL | O_WRONLY, 0666);
    if (fd >= 0) close(fd);
    else if (errno != EEXIST && errno != EROFS) {
        term_print("Cannot open file\n");
        return;
    }
    const char *error = edit_file(name);
    if (error) {
        term_print(error);
        term_putchar('\n');
    }
}

enum { LINE = 2 * USER_PATH_MAX + 16, WORDS = 3 };

/* Single and double quotes group paths. A backslash quotes one character
 * outside single quotes. There is no expansion, globbing or redirection. */
static int split(char *line, char *words[WORDS]) {
    int count = 0;
    char *out = line;
    while (*line) {
        while (*line == ' ') ++line;
        if (!*line) break;
        if (count == WORDS) return -1;
        words[count++] = out;
        char quote = 0;
        while (*line) {
            char c = *line++;
            if (!quote && c == ' ') break;
            if (!quote && (c == '\'' || c == '"')) quote = c;
            else if (c == quote) quote = 0;
            else if (c == '\\' && quote != '\'') {
                if (!*line) return -1;
                *out++ = *line++;
            } else *out++ = c;
        }
        if (quote || out == words[count - 1]) return -1;
        *out++ = 0;
    }
    return count;
}

static bool read_command(char line[LINE]) {
    static char previous[LINE];
    size_t n = 0;
    for (;;) {
        int key = term_getchar();
        if (key == TERM_KEY_CTRL_D) return false;
        if (key == TERM_KEY_ENTER) break;
        if (key == TERM_KEY_CTRL_C || key == TERM_KEY_ESC) {
            n = 0;
            break;
        }
        if (key == TERM_KEY_UP || key == TERM_KEY_DOWN) {
            while (n) {
                term_putchar('\b');
                --n;
            }
            if (key == TERM_KEY_UP) {
                strcpy(line, previous);
                term_print(line);
                n = strlen(line);
            }
        } else if (key == TERM_KEY_BACKSPACE && n) {
            --n;
            term_putchar('\b');
        } else if (key >= 32 && key < 127 && n < LINE - 1) {
            line[n++] = (char)key;
            term_putchar((char)key);
        }
    }
    term_putchar('\n');
    line[n] = 0;
    if (n) strcpy(previous, line);
    return true;
}

int main(void) {
    term_start();
    /* A full data volume must not lock the user out of Shell. */
    if (chdir(SHELL_HOME)) {
        if (!mkdir(SHELL_HOME, 0755)) chdir(SHELL_HOME);
        else if (chdir("/data")) chdir("/");
    }
    help();
    for (;;) {
        char cwd[USER_PATH_MAX + 1], line[LINE], *words[WORDS];
        if (!getcwd(cwd, sizeof(cwd))) return 1;
        term_color(TERM_COLOR_WHITE, TERM_COLOR_BLACK);
        term_print(cwd);
        term_print("> ");
        term_color(TERM_COLOR_LIGHT_GREY, TERM_COLOR_BLACK);
        if (!read_command(line)) return 0;
        int n = split(line, words);
        if (!n) continue;
        if (n < 0) {
            term_print("Check the quotes and number of paths\n");
            continue;
        }
        const char *cmd = words[0], *path = n > 1 ? words[1] : ".";
        if (n == 1 && !strcmp(cmd, "quit")) return 0;
        if (n == 1 && !strcmp(cmd, "help")) help();
        else if (n == 1 && !strcmp(cmd, "pwd")) {
            term_print(cwd);
            term_putchar('\n');
        } else if (n <= 2 && !strcmp(cmd, "cd")) {
            if (chdir(n == 2 ? path : SHELL_HOME)) term_print("Cannot enter folder\n");
        } else if (n <= 2 && !strcmp(cmd, "ls")) list_files(path);
        else if (n <= 2 && !strcmp(cmd, "df")) show_space(path);
        else if (n == 2 && !strcmp(cmd, "mkdir")) {
            if (mkdir(path, 0755)) term_print("Cannot create folder\n");
        } else if (n == 2 && !strcmp(cmd, "rmdir")) {
            if (rmdir(path)) term_print("Cannot remove folder (must be empty)\n");
            else if (access(cwd, F_OK)) chdir("..");
        } else if (n == 2 && !strcmp(cmd, "rm")) {
            if (unlink(path)) term_print("Cannot remove file\n");
        } else if (n == 3 && !strcmp(cmd, "cp")) copy_file(path, words[2]);
        else if (n == 3 && !strcmp(cmd, "mv")) move_file(path, words[2], cwd);
        else if (n == 2 && !strcmp(cmd, "edit")) edit(path);
        else if (n == 2 && !strcmp(cmd, "create")) create_app(path);
        else if (n == 2 && !strcmp(cmd, "build")) build_app(path);
        else if (n == 2 && !strcmp(cmd, "delete")) delete_app(path);
        else if (n == 1 && !strcmp(cmd, "rabbit")) {
            rabbit_prompt(cwd);
            term_color(TERM_COLOR_LIGHT_GREY, TERM_COLOR_BLACK);
            term_clear(-1);
            term_cursor(0, 0);
        } else term_print("Unknown command or wrong arguments. Try help\n");
    }
}
