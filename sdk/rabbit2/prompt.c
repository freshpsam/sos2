/* Shell's prompt for Rabbit2. */
#include "internal.h"
#include "rabbit2.h"
#include "terminal/readline.h"
#include <sos2/terminal.h>
#include <stdlib.h>
#include <string.h>

static R2_BUILTIN(unavailable) {
    return r2_fail(vm, "graphics/audio unavailable in prompt; build as an app");
}
#define UNAVAILABLE(name, args, expected) {#name, r2_b_unavailable, NULL, NULL},
const r2_builtin r2_runtime_builtins[] = {R2_RUNTIME_BUILTINS(UNAVAILABLE)};

/* Recheck the whole editable submission on Enter. Recall and cursor edits
 * can change a quote, comment or opening bracket on an earlier line. */
static bool repl_complete(const char *buf, size_t len) {
    size_t first = strspn(buf, " \t");
    if (buf[first] == ':') return true;

    int depth = 0;
    bool quoted = false, escaped = false, comment = false, blank = true;
    char last = 0;
    for (size_t i = 0; i < len; ++i) {
        char ch = buf[i];
        if (ch == '\n') {
            blank = true;
            comment = escaped = false;
            continue;
        }
        if (ch != ' ' && ch != '\t') blank = false;
        if (comment) continue;
        if (quoted) {
            if (escaped) escaped = false;
            else if (ch == '\\') escaped = true;
            else if (ch == '"') quoted = false;
            continue;
        }
        if (ch == '#') { comment = true; continue; }
        if (ch == ' ' || ch == '\t') continue;
        last = ch;
        if (ch == '"') quoted = true;
        else if (ch == '(' || ch == '[' || ch == '{') ++depth;
        else if ((ch == ')' || ch == ']' || ch == '}') && depth) --depth;
    }
    return !quoted && !depth && (blank || last == ';');
}

int rabbit2_prompt(const char *directory) {
    enum { LINE_SIZE = 32768 };
    char *line = (char *)malloc(LINE_SIZE);
    r2_vm vm;
    r2_vm_init(&vm);
    vm.file_root = directory;
    vm.print_fn = r2_term_print;
    vm.input_fn = r2_term_input;
    vm.poll_fn = r2_term_poll;
    r2_register_builtins(&vm);
    bool ready = line && !vm.has_error;
    term_print(ready ? "Submit with ; or a blank line. Exit with :quit.\n" : "Out of memory\n");

    struct term_history history = {0};
    struct term_line input = {
        .prompt = "rabbit2> ", .history = &history, .complete = repl_complete,
    };
    while (ready) {
        int len = term_readline(&input, line, LINE_SIZE);
        if (len == TERM_LINE_EOF) break;
        if (len == TERM_LINE_FULL) term_print("Input too long; submission discarded\n");
        if (len <= 0) continue;
        char *start = line + strspn(line, " \t");
        if (*start == ':') {
            while (line[len - 1] == ' ' || line[len - 1] == '\t') line[--len] = 0;
            if (!strcmp(start, ":quit")) break;
            term_print("Unknown command. Type :quit to return to Shell.\n");
            continue;
        }
        if (!*start) continue;
        r2_clear_error(&vm);
        r2_closure *script = r2_compile_source(&vm, line, (size_t)len, "<prompt>", true);
        if (script) {
            term_run(1);
            r2_vm_run(&vm, R2_VOBJ(R2_FN, script));
            term_run(0);
        }
        if (vm.has_error) r2_print_error(&vm);
    }
    term_history_clear(&history);
    r2_close_sockets();
    r2_vm_free(&vm);
    free(line);
    return !ready;
}
