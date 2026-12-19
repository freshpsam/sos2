/* Interactive prompts on the desktop and over Telnet. */
#include <stdlib.h>
#include <string.h>
#include <sos2/terminal.h>
#include "readline.h"
#include "surface.h"

#define CTRL(letter) ((letter) - 'A' + 1)

void term_history_clear(struct term_history *h) {
    while (h->count) free(h->lines[--h->count]);
    h->bytes = 0;
}

static void remember(struct term_history *h, const char *line, size_t length) {
    const size_t limit = 64 * 1024;
    if (!h || length >= limit || !line[strspn(line, " \t\n")]) return;
    if (h->count && !strcmp(h->lines[h->count - 1], line)) return;
    char *copy = strdup(line);
    if (!copy) return;
    while (h->count == sizeof(h->lines) / sizeof(*h->lines) || h->bytes + length + 1 > limit) {
        h->bytes -= strlen(h->lines[0]) + 1;
        free(h->lines[0]);
        memmove(h->lines, h->lines + 1, --h->count * sizeof(*h->lines));
    }
    h->lines[h->count++] = copy;
    h->bytes += length + 1;
}

/* Positions are cell offsets from the last row of the prompt. Keep the
 * cursor and the end separately: either can be many screens into a paste. */
struct view {
    int cols, rows, first, top, cursor, end;
    const char *prompt;
};

static const char continuation[] = "... ";

static int advance(int pos, int cols, char c) {
    if (c != '\n') return pos + 1;
    return (pos + cols - 1) / cols * cols + (int)sizeof(continuation) - 1;
}

static int position(const struct view *v, const char *line, size_t at) {
    int pos = v->first;
    for (size_t i = 0; i < at; ++i) pos = advance(pos, v->cols, line[i]);
    return pos;
}

static void draw_char(char c, int next, int cols) {
    if (c == '\n') {
        term_prompt(continuation);
    } else {
        term_putchar(c == '\t' ? ' ' : c);
        if (!(next % cols)) term_putchar('\n');
    }
}

/* Normal typing, including a paste, only echoes the new character. */
static void append(struct view *v, char c) {
    v->end = v->cursor = advance(v->end, v->cols, c);
    draw_char(c, v->cursor, v->cols);
    if (v->cursor / v->cols >= v->top + v->rows) ++v->top;
}

static void display(struct view *v, const char *line, size_t length, size_t at, bool changed) {
    int cols = v->cols;
    int end = changed ? position(v, line, length) : v->end;
    int cursor = at == length ? end : position(v, line, at);
    int top = v->top;
    /* An edit may have removed rows. Keep the cursor in the window and
     * reveal earlier text when space opens up below it. */
    if (end / cols < top + v->rows) top = end / cols - v->rows + 1;
    if (top < 0) top = 0;
    if (cursor / cols < top) top = cursor / cols;
    if (cursor / cols >= top + v->rows) top = cursor / cols - v->rows + 1;

    if (changed || top != v->top) {
        int erase = v->end / cols - v->top + 1;
        if (erase > v->rows) erase = v->rows;
        term_edit_move(v->top - v->cursor / cols, top || v->top ? 0 : v->first, erase);
        if (!top && v->top && v->first)
            term_prompt(v->prompt + strlen(v->prompt) - v->first);

        /* Only repaint the rows that fit. Don't scroll past the cursor
         * when editing the first part of a very long command. */
        int start = top * cols, stop = start + v->rows * cols;
        int pos = v->first;
        for (size_t i = 0; i < length; ++i) {
            char c = line[i];
            int next = advance(pos, cols, c);
            if (next >= stop) {
                if (c != '\n') term_putchar(c == '\t' ? ' ' : c);
                break;
            }
            if (pos >= start) draw_char(c, next, cols);
            else if (next >= start && c == '\n') term_prompt(continuation);
            pos = next;
        }
        v->top = top;
        v->end = end;
        if (end >= stop) {
            term_edit_move(cursor / cols - (top + v->rows - 1), cursor % cols, 0);
            v->cursor = cursor;
            return;
        }
        v->cursor = end;
    }
    if (cursor != v->cursor) term_edit_move(cursor / cols - v->cursor / cols, cursor % cols, 0);
    v->cursor = cursor;
}

static size_t tapped(const struct view *v, const char *line, size_t length, size_t at) {
    int x, y;
    term_edit_tap(&x, &y);
    y += v->cursor / v->cols;
    if (y < 0 || y > v->end / v->cols) return at;
    int pos = v->first;
    for (size_t i = 0; i < length; ++i) {
        if (pos >= y * v->cols + x || (line[i] == '\n' && pos / v->cols == y)) return i;
        pos = advance(pos, v->cols, line[i]);
    }
    return length;
}

static int edit_key(void) {
    int key = term_getchar();
    switch (key) {
        case CTRL('P'): return TERM_KEY_UP;
        case CTRL('N'): return TERM_KEY_DOWN;
        case CTRL('B'): return TERM_KEY_LEFT;
        case CTRL('F'): return TERM_KEY_RIGHT;
        case CTRL('A'): return TERM_KEY_HOME;
        case CTRL('E'): return TERM_KEY_END;
        default: return key;
    }
}

int term_readline(const struct term_line *input, char *line, size_t capacity) {
    if (!capacity) return TERM_LINE_FULL;
    struct term_history *h = input->history;
    size_t index = h ? h->count : 0, length = 0, at = 0, saved_at = 0;
    char *draft = NULL;
    struct view view = {.prompt = input->prompt};
    term_size(&view.cols, &view.rows);
    term_edit_mode(1);
    term_prompt(input->prompt);
    view.first = view.end = view.cursor = (int)(strlen(input->prompt) % view.cols);
    if (!view.first && *input->prompt) term_putchar('\n');
    int status = 0, key;
    line[0] = 0;
    for (;;) {
        key = edit_key();
        if (key == TERM_KEY_CTRL_D || key == TERM_KEY_CTRL_C || key == TERM_KEY_ESC) {
            status = key == TERM_KEY_CTRL_D ? TERM_LINE_EOF : TERM_LINE_CANCEL;
            break;
        }
        if (key == TERM_KEY_ENTER) {
            if (!input->complete || input->complete(line, length)) {
                remember(h, line, length);
                status = (int)length;
                break;
            }
            at = length;
            if (view.cursor != view.end) display(&view, line, length, at, false);
        }

        bool changed = false;
        if (key == TERM_KEY_UP || key == TERM_KEY_DOWN) {
            bool up = key == TERM_KEY_UP;
            if (!h || (up ? !index : index == h->count)) continue;
            size_t next = up ? index - 1 : index + 1;
            const char *entry = next == h->count ? draft : h->lines[next];
            if (strlen(entry) >= capacity) continue;
            if (index == h->count) {
                draft = strdup(line);
                if (!draft) continue;
                saved_at = at;
            }
            index = next;
            length = strlen(entry);
            memcpy(line, entry, length + 1);
            at = length;
            if (index == h->count) {
                free(draft);
                draft = NULL;
                at = saved_at;
            }
            changed = true;
        } else if (key == TERM_KEY_TAP) {
            at = tapped(&view, line, length, at);
        } else if (key == TERM_KEY_LEFT) {
            if (at) --at;
        } else if (key == TERM_KEY_RIGHT) {
            if (at < length) ++at;
        } else if (key == TERM_KEY_HOME) at = 0;
        else if (key == TERM_KEY_END) at = length;
        else if (key == TERM_KEY_BACKSPACE || key == TERM_KEY_DELETE ||
                 key == CTRL('U') || key == CTRL('K') || key == CTRL('W')) {
            size_t from = at, to = at;
            if (key == TERM_KEY_BACKSPACE && at) --from;
            if (key == TERM_KEY_DELETE && at < length) ++to;
            if (key == CTRL('U')) from = 0;
            if (key == CTRL('K')) to = length;
            if (key == CTRL('W')) {
                while (from && line[from - 1] <= ' ') --from;
                while (from && line[from - 1] > ' ') --from;
            }
            if (from == to) continue;
            if (at == length && at == from + 1 &&
                line[from] != '\n' && view.cursor % view.cols) {
                term_putchar('\b');
                view.end = --view.cursor;
                line[--length] = 0;
                at = length;
                continue;
            }
            memmove(line + from, line + to, length - to + 1);
            at = from;
            length -= to - from;
            changed = true;
        } else if ((key >= ' ' && key <= '~') || key == TERM_KEY_ENTER ||
                   (key == '\t' && input->complete)) {
            if (length + 1 >= capacity) {
                /* Discard the entire overlong line, including pending input. */
                while (key != TERM_KEY_ENTER && key != TERM_KEY_CTRL_C &&
                       key != TERM_KEY_CTRL_D && key != TERM_KEY_ESC) key = term_getchar();
                status = key == TERM_KEY_CTRL_D ? TERM_LINE_EOF : TERM_LINE_FULL;
                break;
            }
            memmove(line + at + 1, line + at, length - at + 1);
            line[at++] = (char)key;
            ++length;
            if (at == length) {
                append(&view, (char)key);
                continue;
            }
            changed = true;
        } else continue;
        display(&view, line, length, at, changed);
    }
    free(draft);
    if (view.cursor != view.end) display(&view, line, length, length, false);
    if (key == TERM_KEY_CTRL_C) term_print("^C");
    /* A full row has already advanced to the first cell of the next. */
    if (key == TERM_KEY_CTRL_C || view.end % view.cols) term_putchar('\n');
    term_edit_mode(0);
    if (status < 0) line[0] = 0;
    return status;
}
