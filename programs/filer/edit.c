/* Filer's text editor uses a bounded buffer and the SDK terminal.
 * The status bar has SAVE and CLOSE buttons. A tap places the cursor
 * and a drag scrolls. */
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "filer.h"
#include <sos2/terminal.h>

#define TEXT_SIZE   32768       /* editor capacity, independent of filesystem */
#define MAX_COLS    256          /* upper bound for the visible-line buffer */
#define SAVE_COLS   8           /* "  SAVE  " and "  CLOSE  ", a cell apart at */
#define CLOSE_COLS  9           /* the status bar's right end */

/* The rows in view, which the touch keyboard changes: the text's, then the
 * status bar's. */
static int scr_cols, edit_rows;

static char text[TEXT_SIZE + 1]; /* one extra byte detects an oversized file while reading */
static int text_len;
static int num_lines;
static int use_crlf;
static int cursor_x;
static int cursor_y;
static int scroll_offset;
static int scroll_x;

static const char *filename;
static int modified;
static const char *status_msg;
static int quit_armed;

static void buf_delete(int pos, int length) {
    memmove(&text[pos], &text[pos + length], text_len - pos - length);
    text_len -= length;
    /* A formerly lone CR can become part of the following newline. */
    if (cursor_x > 0 && pos > 0 && pos < text_len &&
        text[pos - 1] == '\r' && text[pos] == '\n') {
        cursor_x--;
    }
}

static int newline_size(int pos) {
    if (pos < text_len && text[pos] == '\n') {
        return 1;
    }
    if (pos + 1 < text_len && text[pos] == '\r' && text[pos + 1] == '\n') {
        return 2;
    }
    return 0;
}

/* Return the newline or end of the buffer after pos. */
static int find_line_end(int pos) {
    int start = pos;
    while (pos < text_len && text[pos] != '\n') {
        pos++;
    }
    if (pos < text_len && pos > start && text[pos - 1] == '\r') {
        return pos - 1;
    }
    return pos;
}

/* Return byte offset in text[] where line y begins. */
static int find_line_start(int y) {
    int pos = 0;
    for (int i = 0; i < y; i++) {
        pos = find_line_end(pos);
        pos += newline_size(pos);
    }
    return pos;
}

/* Return length of line y in text cells. */
static int get_line_len(int y) {
    int s = find_line_start(y);
    return find_line_end(s) - s;
}

static void int_text(int value, char *out) {
    sprintf(out, "%d", value);
}

/* Where a button starts: SAVE is the first, CLOSE the second. */
static int close_col(void) {
    return scr_cols - CLOSE_COLS;
}

static int save_col(void) {
    return close_col() - 1 - SAVE_COLS;
}

/* The bar, one row: a message, or else the file's name and [modified]; the
 * cursor's place; and the two buttons. */
static void draw_status(void) {
    int row = edit_rows;
    int right = save_col() - 1;         /* the text's room, a cell short of SAVE */
    static char shown[MAX_COLS + 1];
    term_color(TERM_COLOR_BLACK, TERM_COLOR_LIGHT_GREY);
    term_clear(row);

    /* Position indicator "L<line>,C<col>", right-aligned to the room. */
    char pos[24];
    pos[0] = 'L';
    int_text(cursor_y + 1, pos + 1);
    strcat(pos, ",C");
    int_text(cursor_x + 1, pos + strlen(pos));
    int pcol = right - (int)strlen(pos);
    if (pcol > 0) {
        term_print_at(pos, pcol, row);
    } else {
        pcol = right;
    }

    /* A message takes the room of the name, which is cut to what is left of
     * the position, and of [modified], which shows if it fits. */
    const char *base = filename;
    for (const char *p = filename; *p; p++) {
        if (*p == '/') {
            base = p + 1;
        }
    }
    int max = pcol - 2;
    if (max > 0) {
        strncpy(shown, status_msg ? status_msg : base, (size_t)max);
        shown[max] = '\0';
        term_print_at(shown, 1, row);
        int mcol = 1 + (int)strlen(shown) + 1;
        if (!status_msg && modified && mcol + 10 < pcol) {
            term_print_at("[modified]", mcol, row);
        }
    }

    term_color(TERM_COLOR_WHITE, TERM_COLOR_DARK_GREY);
    term_print_at("  SAVE  ", save_col(), row);
    term_print_at("  CLOSE  ", close_col(), row);
    term_color(TERM_COLOR_LIGHT_GREY, TERM_COLOR_BLACK);
}

static void draw(void) {
    char visible[MAX_COLS + 1];
    int pos = find_line_start(scroll_offset);

    for (int i = 0; i < edit_rows; i++) {
        term_clear(i);
        int li = scroll_offset + i;
        if (li < num_lines) {
            int end = find_line_end(pos);
            int len = end - pos;

            if (len > scroll_x) {
                int n = len - scroll_x;
                if (n > scr_cols) {
                    n = scr_cols;
                }
                memcpy(visible, &text[pos + scroll_x], n);
                visible[n] = '\0';
                term_print_at(visible, 0, i);
            }
            pos = end + newline_size(end);
        }
    }
    draw_status();
    term_cursor(cursor_x - scroll_x, cursor_y - scroll_offset);
}

static void insert_char(char c) {
    int length = c == '\n' && use_crlf ? 2 : 1;
    if (length > TEXT_SIZE - text_len) {
        status_msg = "Buffer full (32 KB editor limit)";
        return;
    }
    int pos = find_line_start(cursor_y) + cursor_x;
    memmove(&text[pos + length], &text[pos], text_len - pos);
    if (length == 2) {
        text[pos++] = '\r';
    }
    text[pos] = c;
    text_len += length;
    if (c == '\n') {
        num_lines++;
        cursor_y++;
        cursor_x = 0;
    } else {
        cursor_x++;
    }
    modified = 1;
}

static void backspace(void) {
    if (cursor_x > 0) {
        cursor_x--;
        buf_delete(find_line_start(cursor_y) + cursor_x, 1);
        modified = 1;
    } else if (cursor_y > 0) {
        int prev_start = find_line_start(cursor_y - 1);
        int prev_end = find_line_end(prev_start);
        cursor_x = prev_end - prev_start;
        buf_delete(prev_end, newline_size(prev_end));
        num_lines--;
        cursor_y--;
        modified = 1;
    }
}

static void delete(void) {
    int pos = find_line_start(cursor_y) + cursor_x;
    if (pos < text_len) {
        int length = newline_size(pos);
        if (length) {
            num_lines--;
        }
        buf_delete(pos, length ? length : 1);
        modified = 1;
    }
}

/* The text is staged beside the file: even a short write or a failed close
 * leaves the previously saved file intact. */
static int write_text(void) {
    static const char suffix[] = ".saving";
    char temporary[USER_PATH_MAX + 1];
    if (strlen(filename) + sizeof(suffix) > sizeof(temporary)) return 0;
    strcpy(temporary, filename);
    strcat(temporary, suffix);
    FILE *file = fopen(temporary, "wb");
    if (!file) return 0;
    size_t done = fwrite(text, 1, (size_t)text_len, file);
    if (!fclose(file) && done == (size_t)text_len && !rename(temporary, filename)) return 1;
    unlink(temporary);
    return 0;
}

static void save(void) {
    if (write_text()) {
        modified = 0;
        status_msg = "Saved";
    } else {
        status_msg = "Save failed";
    }
}

static const char *load(void) {
    FILE *file = fopen(filename, "rb");
    if (!file) return "Cannot read the file";
    setvbuf(file, 0, _IONBF, 0); /* one read, straight into text */
    int n = (int)fread(text, 1, sizeof(text), file);
    int failed = ferror(file);
    fclose(file);
    if (failed) return "Cannot read the file";
    if (n > TEXT_SIZE) return "Too large for the editor: over 32 KiB";
    if (memchr(text, '\0', (size_t)n)) return "Not a text file";
    text_len = n;
    num_lines = 1;
    for (int i = 0; i < n; i++) {
        if (text[i] == '\n') {
            if (num_lines == 1) {
                use_crlf = i > 0 && text[i - 1] == '\r';
            }
            num_lines++;
        }
    }
    return NULL;
}

static void ensure_scroll(void) {
    if (cursor_y < scroll_offset) {
        scroll_offset = cursor_y;
    }
    if (cursor_y >= scroll_offset + edit_rows) {
        scroll_offset = cursor_y - edit_rows + 1;
    }
    if (cursor_x < scroll_x) {
        scroll_x = cursor_x;
    }
    if (cursor_x >= scroll_x + scr_cols) {
        scroll_x = cursor_x - scr_cols + 1;
    }
}

/* The console's width and the rows in view, less the status bar's. */
static void measure(void) {
    int scr_rows;
    term_size(&scr_cols, &scr_rows);
    if (scr_cols > MAX_COLS) {
        scr_cols = MAX_COLS;
    }
    edit_rows = term_visible_rows() - 1;
    if (edit_rows < 1) {
        edit_rows = 1;
    }
}

/* Put the cursor on the line and column in view at a cell, or as near as
 * the text reaches. */
static void place_cursor(int col, int row) {
    cursor_y = scroll_offset + row;
    if (cursor_y > num_lines - 1) {
        cursor_y = num_lines - 1;
    }
    int len = get_line_len(cursor_y);
    cursor_x = scroll_x + col;
    if (cursor_x > len) {
        cursor_x = len;
    }
}

/* Move the view by lines. The cursor stays in view, so it moves with the
 * view's edge. */
static void scroll_view(int lines) {
    int last = num_lines - edit_rows;
    scroll_offset += lines;
    if (scroll_offset > last) {
        scroll_offset = last;
    }
    if (scroll_offset < 0) {
        scroll_offset = 0;
    }
    int row = cursor_y - scroll_offset;
    if (row < 0 || row >= edit_rows) {
        place_cursor(cursor_x - scroll_x, row < 0 ? 0 : edit_rows - 1);
    }
}

const char *edit_file(const char *path) {
    filename = path;
    text_len = cursor_x = cursor_y = scroll_offset = scroll_x = 0;
    use_crlf = modified = quit_armed = 0;
    status_msg = 0;
    struct stat info;
    if (stat(filename, &info) || !S_ISREG(info.st_mode)) {
        return "Not a file";
    }
    const char *problem = load();
    if (problem) return problem;

    term_color(TERM_COLOR_LIGHT_GREY, TERM_COLOR_BLACK);
    term_clear(-1);
    measure();
    draw();

    for (;;) {
        int c = term_getchar();

        status_msg = 0;
        int closing = c == TERM_KEY_CTRL_Q;
        if (c == TERM_KEY_TAP) {
            int col, row;
            term_tap(&col, &row);
            if (row < edit_rows) {
                place_cursor(col, row);
            } else if (row == edit_rows && col >= close_col()) {
                closing = 1;
            } else if (row == edit_rows && col >= save_col() && col < save_col() + SAVE_COLS) {
                c = TERM_KEY_CTRL_S;
            }
        }
        if (!closing) {
            quit_armed = 0;
        }

        if (closing) {
            if (!modified || quit_armed) {
                term_clear(-1);
                return NULL;
            }
            quit_armed = 1;
            status_msg = "Unsaved: CLOSE again discards them";
        }
        switch (c) {
            case TERM_KEY_CTRL_S:
                save();
                break;
            case TERM_KEY_RESIZE:
                measure();
                break;
            case TERM_KEY_SCROLL_UP:
                scroll_view(-1);
                break;
            case TERM_KEY_SCROLL_DOWN:
                scroll_view(1);
                break;
            case TERM_KEY_UP:
                if (cursor_y > 0) {
                    cursor_y--;
                    int len = get_line_len(cursor_y);
                    if (cursor_x > len) {
                        cursor_x = len;
                    }
                }
                break;
            case TERM_KEY_DOWN:
                if (cursor_y < num_lines - 1) {
                    cursor_y++;
                    int len = get_line_len(cursor_y);
                    if (cursor_x > len) {
                        cursor_x = len;
                    }
                }
                break;
            case TERM_KEY_LEFT:
                if (cursor_x > 0) {
                    cursor_x--;
                } else if (cursor_y > 0) {
                    cursor_y--;
                    cursor_x = get_line_len(cursor_y);
                }
                break;
            case TERM_KEY_RIGHT: {
                int len = get_line_len(cursor_y);
                if (cursor_x < len) {
                    cursor_x++;
                } else if (cursor_y < num_lines - 1) {
                    cursor_y++;
                    cursor_x = 0;
                }
                break;
            }
            case TERM_KEY_HOME:
                cursor_x = 0;
                break;
            case TERM_KEY_END:
                cursor_x = get_line_len(cursor_y);
                break;
            case TERM_KEY_DELETE:
                delete();
                break;
            case '\b':
                backspace();
                break;
            case '\n':
                insert_char('\n');
                break;
            default:
                if (c >= 32 && c < 0x7F) {
                    insert_char((char)c);
                }
                break;
        }

        ensure_scroll();
        draw();
    }
}
