/* /bin/shell. Commands share a working directory. Shell has the
 * full persistent filesystem view and a private temporary directory. */
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sos2/terminal.h>
#include "terminal/readline.h"
#include "terminal/surface.h"
#include "rabbit2/rabbit2.h"
#include "shell.h"
#include "app.h"

static void help(void) {
    enum { GROUPS = 5, MIN_COLS = 59 };
    static const char *const lines[][GROUPS] = {
        {"FOLDERS",   "FILES",      "APPS",         "SHELL",   "SYSTEM"},
        {"ls [DIR]",  "edit FILE",  "create ID",    "rabbit2", "kernel FILE [MIN]"},
        {"cd [DIR]",  "rm FILE",    "delete ID",    "help",    "log [prev]"},
        {"mkdir DIR", "cp FROM TO", "build ID",     "quit",    "df [PATH]"},
        {"rmdir DIR", "mv FROM TO", "test ID [IN]", NULL,      "reboot"},
        {NULL,        NULL,         "agent ID",     NULL,      NULL},
    };
    /* At minimum width, leave one space between columns and 17 cells
     * for "kernel FILE [MIN]" in the last column. */
    static const int start[GROUPS] = {0, 10, 21, 34, 42};
    int cols, rows;
    term_size(&cols, &rows);
    term_putchar('\n');
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); ++i) {
        term_color(i ? TERM_COLOR_LIGHT_GREY : TERM_COLOR_WHITE, TERM_COLOR_BLACK);
        int col = 0;
        for (int j = 0; j < GROUPS; ++j) {
            const char *text = lines[i][j];
            if (!text) continue;
            int target = start[j] + (j + 1) * (cols - MIN_COLS) / (GROUPS + 1);
            while (col < target) {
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

int main(void) {
    term_start();
    term_scrollback();
    /* A full data volume must not lock the user out of Shell. */
    if (chdir(SHELL_HOME)) {
        if (!mkdir(SHELL_HOME, 0755)) chdir(SHELL_HOME);
        else if (chdir("/data")) chdir("/");
    }
    help();
    struct term_history history = {0};
    for (;;) {
        char cwd[USER_PATH_MAX + 1], line[LINE], *words[WORDS];
        if (!getcwd(cwd, sizeof(cwd))) return 1;
        char prompt[sizeof(cwd) + 2];
        snprintf(prompt, sizeof(prompt), "%s> ", cwd);
        struct term_line input = {.prompt = prompt, .history = &history};
        int length = term_readline(&input, line, sizeof(line));
        if (length == TERM_LINE_EOF) break;
        if (length == TERM_LINE_FULL) term_print("Command too long, discarded\n");
        if (length <= 0) continue;
        int n = split(line, words);
        if (!n) continue;
        if (n < 0) {
            term_print("Check the quotes and number of paths\n");
            continue;
        }
        const char *cmd = words[0], *path = n > 1 ? words[1] : ".";
        if (n == 1 && !strcmp(cmd, "quit")) break;
        if (n == 1 && !strcmp(cmd, "help")) help();
        else if (n <= 2 && !strcmp(cmd, "cd")) {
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
        else if (n == 2 && !strcmp(cmd, "build")) build_app(path, INSTALL_ONLY, NULL, NULL);
        else if ((n == 2 || n == 3) && !strcmp(cmd, "test")) {
            char input[LINE + 1] = "";
            struct build_log log = {0};
            if (n == 3) strcat(strcpy(input, words[2]), "\n");
            term_run(1);
            build_app(path, TEST_ONLY, input, &log);
            term_print(log.text);
            term_run(0);
        } else if (n == 2 && !strcmp(cmd, "agent")) agent(path);
        else if (!strcmp(cmd, "agent"))
            term_print("agent ID  Configure with edit " SHELL_CONFIG "\n");
        else if (n == 2 && !strcmp(cmd, "delete")) delete_app(path);
        else if (n == 1 && !strcmp(cmd, "rabbit2")) rabbit2_prompt(cwd);
        else if (!system_command(n, words))
            term_print("Unknown command or wrong arguments. Try help\n");
    }
    term_history_clear(&history);
    return 0;
}
