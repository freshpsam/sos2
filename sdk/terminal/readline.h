#ifndef SOS2_TERMINAL_READLINE_H
#define SOS2_TERMINAL_READLINE_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Zero-initialize one history per interactive session. Entries are copies,
 * so callers can parse the accepted buffer in place. */
struct term_history {
    char *lines[32];
    size_t count, bytes;
};
void term_history_clear(struct term_history *history);

struct term_line {
    const char *prompt;
    struct term_history *history; /* NULL disables history */
    /* When supplied, Enter continues the submission with "... " until
     * complete returns true. The whole submission is one history entry. */
    bool (*complete)(const char *text, size_t length);
};

enum { TERM_LINE_EOF = -1, TERM_LINE_CANCEL = -2, TERM_LINE_FULL = -3 };
/* Returns the length excluding the NUL, or a negative status above. */
int term_readline(const struct term_line *input, char *buffer, size_t capacity);

#ifdef __cplusplus
}
#endif
#endif
