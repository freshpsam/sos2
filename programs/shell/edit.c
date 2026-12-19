/* Shell's editor. Tap the text to move the cursor, or a shortcut to use it
 * without a Ctrl key. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <desktop_ui.h>
#include <sos2/terminal.h>
#include "../../sdk/terminal/surface.h"
#include "shell.h"

#define TEXT_SIZE   32768       /* editor capacity, independent of filesystem */
#define MAX_COLS    256          /* upper bound for the visible-line buffer */
#define TAB_WIDTH   4            /* tab stops every 4 columns (1 to 4 spaces) */
/* The rows in view, which the touch keyboard changes: the text's, then the
 * status bar's. */
static int scr_cols, edit_rows;
static int screen_width;

static char text[TEXT_SIZE + 1]; /* one extra byte detects an oversized file while reading */
static int text_len;
static int num_lines;
static int use_crlf;
static int cursor_x;
static int cursor_y;
static int desired_col;          /* visual column kept across vertical moves, or -1 */
static int scroll_offset;
static int scroll_x;             /* leftmost visible display column */

static const char *filename;
static int modified;
static const char *status_msg;
static int quit_armed;

enum syntax_lang {
    SYN_NONE = 0,
    SYN_C,
    SYN_RA2,
    SYN_JSON,
};

enum {
    HL_NORMAL  = TERM_COLOR_LIGHT_GREY,
    HL_COMMENT = TERM_COLOR_CYAN,
    HL_KEYWORD = TERM_COLOR_YELLOW,
    HL_TYPE    = TERM_COLOR_LIGHT_CYAN,
    HL_STRING  = TERM_COLOR_LIGHT_GREEN,
    HL_NUMBER  = TERM_COLOR_LIGHT_MAGENTA,
    HL_PREPROC = TERM_COLOR_LIGHT_RED,
};

static enum syntax_lang syntax;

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

/* Return length of line y in bytes. */
static int get_line_len(int y) {
    int s = find_line_start(y);
    return find_line_end(s) - s;
}

/* Display width of character c starting at 0-based visual column col. */
static int char_width(char c, int col) {
    if (c == '\t') {
        return TAB_WIDTH - (col % TAB_WIDTH);
    }
    return 1;
}

/* Display column of byte offset x within the line text[start .. start + len). */
static int line_col(int start, int len, int x) {
    if (x > len) x = len;
    int col = 0;
    for (int i = 0; i < x; i++) {
        col += char_width(text[start + i], col);
    }
    return col;
}

/* Byte offset within text[start .. start + len) corresponding to visual column target. */
static int line_index_for_col(int start, int len, int target) {
    int col = 0;
    for (int i = 0; i < len; i++) {
        int w = char_width(text[start + i], col);
        if (col + w > target) {
            return i;
        }
        col += w;
    }
    return len;
}

/* Current cursor display column (0-based). */
static int cursor_col(void) {
    int start = find_line_start(cursor_y);
    int len = find_line_end(start) - start;
    return line_col(start, len, cursor_x);
}

static bool ext_eq(const char *ext, const char *want) {
    for (; *ext && *want; ext++, want++) {
        char a = (*ext >= 'A' && *ext <= 'Z') ? (char)(*ext + ('a' - 'A')) : *ext;
        if (a != *want) return false;
    }
    return *ext == '\0' && *want == '\0';
}

static enum syntax_lang detect_syntax(const char *path) {
    if (!path) return SYN_NONE;
    const char *dot = NULL;
    for (const char *p = path; *p; p++) {
        if (*p == '/') dot = NULL;
        else if (*p == '.') dot = p;
    }
    if (!dot) return SYN_NONE;
    if (ext_eq(dot, ".c") || ext_eq(dot, ".h") || ext_eq(dot, ".cc") ||
        ext_eq(dot, ".cpp") || ext_eq(dot, ".hpp")) {
        return SYN_C;
    }
    if (ext_eq(dot, ".ra2")) return SYN_RA2;
    if (ext_eq(dot, ".json")) return SYN_JSON;
    return SYN_NONE;
}

static bool is_ident_start(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static bool is_ident_cont(char c) {
    return is_ident_start(c) || (c >= '0' && c <= '9');
}

static bool is_digit(char c) {
    return c >= '0' && c <= '9';
}

static bool is_hex_digit(char c) {
    return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static bool word_in_list(const char *word, int len, const char *const *list) {
    for (int i = 0; list[i]; i++) {
        if ((int)strlen(list[i]) == len && memcmp(word, list[i], (size_t)len) == 0) {
            return true;
        }
    }
    return false;
}

static uint8_t classify_word(const char *word, int len) {
    static const char *const c_keywords[] = {
        "auto", "break", "case", "const", "continue", "default", "do", "else",
        "enum", "extern", "for", "goto", "if", "inline", "register", "restrict",
        "return", "sizeof", "static", "struct", "switch", "typedef", "union",
        "volatile", "while", "_Alignas", "_Alignof", "_Atomic", "_Generic",
        "_Noreturn", "_Static_assert", "_Thread_local", NULL
    };
    static const char *const c_types[] = {
        "bool", "char", "double", "float", "int", "long", "short", "signed",
        "unsigned", "void", "_Bool", "size_t", "ssize_t", "ptrdiff_t",
        "intptr_t", "uintptr_t", "int8_t", "int16_t", "int32_t", "int64_t",
        "uint8_t", "uint16_t", "uint32_t", "uint64_t", "FILE", NULL
    };
    static const char *const c_literals[] = {"true", "false", "NULL", NULL};
    static const char *const ra2_keywords[] = {
        "func", "var", "if", "else", "while", "for", "in",
        "break", "continue", "return", "import", NULL
    };
    static const char *const ra2_types[] = {"int", "float", "str", "vec2", "vec3", "vec4", NULL};
    static const char *const ra2_literals[] = {"true", "false", "nil", NULL};
    static const char *const json_literals[] = {"true", "false", "null", NULL};

    if (syntax == SYN_C) {
        if (word_in_list(word, len, c_keywords)) return HL_KEYWORD;
        if (word_in_list(word, len, c_types)) return HL_TYPE;
        if (word_in_list(word, len, c_literals)) return HL_NUMBER;
    } else if (syntax == SYN_RA2) {
        if (word_in_list(word, len, ra2_keywords)) return HL_KEYWORD;
        if (word_in_list(word, len, ra2_types)) return HL_TYPE;
        if (word_in_list(word, len, ra2_literals)) return HL_NUMBER;
    } else if (syntax == SYN_JSON) {
        if (word_in_list(word, len, json_literals)) return HL_NUMBER;
    }
    return HL_NORMAL;
}

static int scan_number(int j, int end) {
    int s = j;
    if (syntax == SYN_JSON && text[j] == '-') j++;
    if (syntax != SYN_JSON && text[j] == '0' && j + 1 < end &&
        (text[j + 1] == 'x' || text[j + 1] == 'X' || text[j + 1] == 'b' || text[j + 1] == 'B')) {
        bool hex = (text[j + 1] == 'x' || text[j + 1] == 'X');
        j += 2;
        while (j < end && (hex ? is_hex_digit(text[j]) : (text[j] == '0' || text[j] == '1'))) j++;
        if (hex && j < end && text[j] == '.') {
            j++;
            while (j < end && is_hex_digit(text[j])) j++;
        }
        if (hex && j < end && (text[j] == 'p' || text[j] == 'P')) {
            int e = j + 1;
            if (e < end && (text[e] == '+' || text[e] == '-')) e++;
            if (e < end && is_digit(text[e])) {
                j = e + 1;
                while (j < end && is_digit(text[j])) j++;
            }
        }
    } else {
        while (j < end && is_digit(text[j])) j++;
        if (j < end && text[j] == '.') {
            j++;
            while (j < end && is_digit(text[j])) j++;
        }
        if (j < end && (text[j] == 'e' || text[j] == 'E')) {
            int e = j + 1;
            if (e < end && (text[e] == '+' || text[e] == '-')) e++;
            if (e < end && is_digit(text[e])) {
                j = e + 1;
                while (j < end && is_digit(text[j])) j++;
            }
        }
    }
    if (syntax == SYN_C) {
        while (j < end && (text[j] == 'u' || text[j] == 'U' || text[j] == 'l' ||
                           text[j] == 'L' || text[j] == 'f' || text[j] == 'F')) {
            j++;
        }
    } else if (syntax == SYN_RA2) {
        if (j < end && text[j] == 'f') j++;
    }
    return j > s ? j : s + 1;
}

static void emit_span(int start, int span_end, uint8_t color, int *col,
                      char *out_ch, uint8_t *out_fg, int *out_len) {
    if (!out_ch) return;
    for (int j = start; j < span_end && *out_len < scr_cols; j++) {
        if (text[j] == '\t') {
            int w = TAB_WIDTH - (*col % TAB_WIDTH);
            for (int k = 0; k < w && *out_len < scr_cols; k++, (*col)++) {
                if (*col >= scroll_x) {
                    out_ch[*out_len] = ' ';
                    out_fg[*out_len] = color;
                    (*out_len)++;
                }
            }
        } else {
            if (*col >= scroll_x) {
                out_ch[*out_len] = text[j];
                out_fg[*out_len] = color;
                (*out_len)++;
            }
            (*col)++;
        }
    }
}

/* Lex text[pos..end), updating C multiline comment state and filling visible cells if out_ch != NULL. */
static void highlight_line(int pos, int end, bool *in_comment,
                           char *out_ch, uint8_t *out_fg, int *out_len) {
    int col = 0;
    if (out_len) *out_len = 0;
    if (syntax == SYN_NONE) {
        emit_span(pos, end, HL_NORMAL, &col, out_ch, out_fg, out_len);
        return;
    }

    bool line_start = true;
    int j = pos;
    while (j < end) {
        if (syntax == SYN_C && *in_comment) {
            int k = j;
            while (k < end) {
                if (k + 1 < end && text[k] == '*' && text[k + 1] == '/') {
                    k += 2;
                    *in_comment = false;
                    break;
                }
                k++;
            }
            emit_span(j, k, HL_COMMENT, &col, out_ch, out_fg, out_len);
            j = k;
            line_start = false;
            continue;
        }

        if (text[j] == ' ' || text[j] == '\t') {
            int k = j + 1;
            while (k < end && (text[k] == ' ' || text[k] == '\t')) k++;
            emit_span(j, k, HL_NORMAL, &col, out_ch, out_fg, out_len);
            j = k;
            continue;
        }

        if (syntax == SYN_C && line_start && text[j] == '#') {
            int k = j + 1;
            while (k < end && (text[k] == ' ' || text[k] == '\t')) k++;
            int wstart = k;
            while (k < end && is_ident_cont(text[k])) k++;
            emit_span(j, k, HL_PREPROC, &col, out_ch, out_fg, out_len);
            if (k - wstart == 7 && memcmp(&text[wstart], "include", 7) == 0) {
                int ws = k;
                while (k < end && (text[k] == ' ' || text[k] == '\t')) k++;
                emit_span(ws, k, HL_NORMAL, &col, out_ch, out_fg, out_len);
                if (k < end && text[k] == '<') {
                    int h = k + 1;
                    while (h < end && text[h] != '>') h++;
                    if (h < end) h++;
                    emit_span(k, h, HL_STRING, &col, out_ch, out_fg, out_len);
                    k = h;
                }
            }
            j = k;
            line_start = false;
            continue;
        }
        line_start = false;

        if (syntax == SYN_C && text[j] == '/' && j + 1 < end && text[j + 1] == '/') {
            emit_span(j, end, HL_COMMENT, &col, out_ch, out_fg, out_len);
            j = end;
            continue;
        }
        if (syntax == SYN_C && text[j] == '/' && j + 1 < end && text[j + 1] == '*') {
            *in_comment = true;
            int k = j + 2;
            while (k < end) {
                if (k + 1 < end && text[k] == '*' && text[k + 1] == '/') {
                    k += 2;
                    *in_comment = false;
                    break;
                }
                k++;
            }
            emit_span(j, k, HL_COMMENT, &col, out_ch, out_fg, out_len);
            j = k;
            continue;
        }
        if (syntax == SYN_RA2 && text[j] == '#') {
            emit_span(j, end, HL_COMMENT, &col, out_ch, out_fg, out_len);
            j = end;
            continue;
        }

        if (text[j] == '"' || (syntax == SYN_C && text[j] == '\'')) {
            char quote = text[j];
            int k = j + 1;
            while (k < end) {
                if (text[k] == '\\' && k + 1 < end) {
                    k += 2;
                } else if (text[k] == quote) {
                    k++;
                    break;
                } else {
                    k++;
                }
            }
            uint8_t color = HL_STRING;
            if (syntax == SYN_JSON && quote == '"') {
                int p = k;
                while (p < end && (text[p] == ' ' || text[p] == '\t')) p++;
                if (p < end && text[p] == ':') color = HL_TYPE;
            }
            emit_span(j, k, color, &col, out_ch, out_fg, out_len);
            j = k;
            continue;
        }

        if (is_digit(text[j]) ||
            (syntax != SYN_JSON && text[j] == '.' && j + 1 < end && is_digit(text[j + 1])) ||
            (syntax == SYN_JSON && text[j] == '-' && j + 1 < end && is_digit(text[j + 1]))) {
            int k = scan_number(j, end);
            emit_span(j, k, HL_NUMBER, &col, out_ch, out_fg, out_len);
            j = k;
            continue;
        }

        if (is_ident_start(text[j])) {
            int k = j + 1;
            while (k < end && is_ident_cont(text[k])) k++;
            uint8_t color = classify_word(&text[j], k - j);
            emit_span(j, k, color, &col, out_ch, out_fg, out_len);
            j = k;
            continue;
        }

        emit_span(j, j + 1, HL_NORMAL, &col, out_ch, out_fg, out_len);
        j++;
    }
}

/* The two buttons line up with Paste and Hide on the keyboard. */
enum { STATUS_ROWS = CONTROL_HEIGHT / CELL_H };
_Static_assert(STATUS_ROWS * CELL_H == CONTROL_HEIGHT, "editor buttons span whole terminal rows");
static int quit_x(void) { return screen_width - DESKTOP_MARGIN - BUTTON_WIDTH; }
static int save_x(void) { return quit_x() - BUTTON_PITCH; }

static void shortcut(struct framebuffer *bar, int x, const char *label, const char *keys) {
    gfx_rect(bar, x, 0, BUTTON_WIDTH, CONTROL_HEIGHT, DESKTOP_BUTTON);
    gfx_text(bar, x + (BUTTON_WIDTH - gfx_text_width(label, DESKTOP_SCALE)) / 2,
             DESKTOP_TITLE_OFFSET, label, DESKTOP_SCALE, DESKTOP_TEXT);
    gfx_text(bar, x + (BUTTON_WIDTH - gfx_text_width(keys, 1)) / 2,
             DESKTOP_STATUS_OFFSET, keys, 1, DESKTOP_MUTED);
}

/* Show the filename, cursor position and editor controls. */
static void draw_status(int cur_col) {
    char pos[40];
    snprintf(pos, sizeof(pos), "L%d,C%d%s", cursor_y + 1, cur_col + 1,
             screen_width && modified ? " [modified]" : "");

    const char *base = filename;
    for (const char *p = filename; *p; p++) {
        if (*p == '/') base = p + 1;
    }
    if (screen_width) {
        struct framebuffer bar = term_rows(edit_rows, STATUS_ROWS);
        int room = save_x() - DESKTOP_SPACE - DESKTOP_MARGIN;
        gfx_rect(&bar, 0, 0, screen_width, CONTROL_HEIGHT, DESKTOP_BACKGROUND);
        gfx_text_within(&bar, DESKTOP_MARGIN, DESKTOP_TITLE_OFFSET, status_msg ? status_msg : base,
                        DESKTOP_SCALE, DESKTOP_TEXT, room);
        gfx_text(&bar, DESKTOP_MARGIN, DESKTOP_STATUS_OFFSET, pos, 1, DESKTOP_MUTED);
        shortcut(&bar, save_x(), "SAVE", "Ctrl+S");
        shortcut(&bar, quit_x(), "QUIT", "Ctrl+Q");
        return;
    }

    /* Telnet keeps its single line of text, with the shortcuts at the right. */
    char shown[MAX_COLS + 1];
    const char *shortcuts = "Ctrl+S SAVE Ctrl+Q QUIT";
    int right = scr_cols - (int)strlen(shortcuts);
    int pcol = right - 1 - (int)strlen(pos);
    snprintf(shown, sizeof(shown), "%.*s", pcol - 2, status_msg ? status_msg : base);
    term_clear(edit_rows);
    term_print_at(shown, 1, edit_rows);
    int mcol = 2 + (int)strlen(shown);
    if (!status_msg && modified && mcol + 10 < pcol)
        term_print_at("[modified]", mcol, edit_rows);
    term_print_at(pos, pcol, edit_rows);
    term_print_at(shortcuts, right, edit_rows);
}

static void draw(void) {
    char visible[MAX_COLS + 1];
    uint8_t fg_buf[MAX_COLS];
    bool in_comment = false;
    int pos = 0;

    for (int li = 0; li < scroll_offset; li++) {
        int end = find_line_end(pos);
        if (syntax == SYN_C) {
            highlight_line(pos, end, &in_comment, NULL, NULL, NULL);
        }
        pos = end + newline_size(end);
    }

    uint8_t cur_fg = TERM_COLOR_LIGHT_GREY;
    term_color(cur_fg, TERM_COLOR_BLACK);

    for (int i = 0; i < edit_rows; i++) {
        if (cur_fg != TERM_COLOR_LIGHT_GREY) {
            cur_fg = TERM_COLOR_LIGHT_GREY;
            term_color(cur_fg, TERM_COLOR_BLACK);
        }
        term_clear(i);
        int li = scroll_offset + i;
        if (li < num_lines) {
            int end = find_line_end(pos);
            int out = 0;
            highlight_line(pos, end, &in_comment, visible, fg_buf, &out);

            int c = 0;
            while (c < out) {
                uint8_t run_fg = fg_buf[c];
                int start = c;
                while (c < out && fg_buf[c] == run_fg) c++;
                if (run_fg != cur_fg) {
                    cur_fg = run_fg;
                    term_color(cur_fg, TERM_COLOR_BLACK);
                }
                char saved = visible[c];
                visible[c] = '\0';
                term_print_at(&visible[start], start, i);
                visible[c] = saved;
            }
            pos = end + newline_size(end);
        }
    }
    if (cur_fg != TERM_COLOR_LIGHT_GREY) {
        term_color(TERM_COLOR_LIGHT_GREY, TERM_COLOR_BLACK);
    }
    int cur_col = cursor_col();
    draw_status(cur_col);
    term_cursor(cur_col - scroll_x, cursor_y - scroll_offset);
}

/* Normalize newlines in the input and make room for the whole edit once. */
static void insert_text(char *input, int n) {
    int used = 0, lines = 0;
    for (int i = 0; i < n; i++) {
        unsigned char c = input[i];
        if (c == '\r') {
            if (i + 1 < n && input[i + 1] == '\n') continue;
            c = '\n';
        }
        if (c == '\n') lines++;
        else if ((c < 32 && c != '\t') || c == 127) {
            status_msg = "Cannot paste control characters";
            return;
        }
        input[used++] = c;
    }
    int length = used + lines * use_crlf;
    if (length > TEXT_SIZE - text_len) {
        status_msg = "Buffer full (32 KiB limit)";
        return;
    }
    int pos = find_line_start(cursor_y) + cursor_x;
    memmove(&text[pos + length], &text[pos], text_len - pos);
    for (int i = 0; i < used; i++) {
        if (input[i] == '\n') {
            if (use_crlf) text[pos++] = '\r';
            cursor_x = 0;
        } else {
            cursor_x++;
        }
        text[pos++] = input[i];
    }
    text_len += length;
    num_lines += lines;
    cursor_y += lines;
    modified = 1;
}

static void paste_text(void) {
    /* A CRLF pair can shrink to one byte in an LF file. */
    int size = sos2_clipboard_read(NULL, 0);
    if (size <= 0) return;
    if (size > 2 * (TEXT_SIZE - text_len)) {
        status_msg = "Buffer full (32 KiB limit)";
        return;
    }
    char *input = malloc(size);
    int n = input ? sos2_clipboard_read(input, size) : -1;
    if (n < 0 || n > size) status_msg = "Cannot read clipboard";
    else if (n) insert_text(input, n);
    free(input);
}

static void clamp_cursor_utf8(void) {
    int start = find_line_start(cursor_y);
    int len = find_line_end(start) - start;
    if (cursor_x > len) cursor_x = len;
    while (cursor_x > 0 && cursor_x < len && ((unsigned char)text[start + cursor_x] & 0xc0) == 0x80)
        cursor_x--;
}

static void move_to_line(int y) {
    if (desired_col < 0) {
        desired_col = cursor_col();
    }
    cursor_y = y;
    int start = find_line_start(cursor_y);
    int len = find_line_end(start) - start;
    cursor_x = line_index_for_col(start, len, desired_col);
    clamp_cursor_utf8();
}

static void backspace(void) {
    if (cursor_x > 0) {
        int start = find_line_start(cursor_y);
        int end = cursor_x;
        do cursor_x--;
        while (cursor_x > 0 && ((unsigned char)text[start + cursor_x] & 0xc0) == 0x80);
        buf_delete(start + cursor_x, end - cursor_x);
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
        } else {
            length = 1;
            while (pos + length < text_len &&
                   ((unsigned char)text[pos + length] & 0xc0) == 0x80)
                length++;
        }
        buf_delete(pos, length);
        modified = 1;
    }
}

static void save(void) {
    if (save_text(filename, text, (size_t)text_len)) {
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
    for (int i = 0; i < n; i++) {
        unsigned char c = (unsigned char)text[i];
        if ((c < 32 && c != '\t' && c != '\n' && c != '\r') || c == 127) return "Not a text file";
    }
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
    int col = cursor_col();
    if (col < scroll_x) {
        scroll_x = col;
    }
    if (col >= scroll_x + scr_cols) {
        scroll_x = col - scr_cols + 1;
    }
}

/* The console's width and the rows in view, less the status bar's. */
static void measure(void) {
    int scr_rows;
    term_size(&scr_cols, &scr_rows);
    if (scr_cols > MAX_COLS) {
        scr_cols = MAX_COLS;
    }
    edit_rows = term_visible_rows() - (screen_width ? STATUS_ROWS : 1);
    if (edit_rows < 1) {
        edit_rows = 1;
    }
}

const char *edit_file(const char *path) {
    filename = path;
    syntax = detect_syntax(path);
    text_len = cursor_x = cursor_y = scroll_offset = scroll_x = 0;
    desired_col = -1;
    use_crlf = modified = quit_armed = 0;
    status_msg = 0;
    struct stat info;
    if (stat(filename, &info) || !S_ISREG(info.st_mode)) {
        return "Not a file";
    }
    const char *problem = load();
    if (problem) return problem;

    int rows;
    term_display(&screen_width, &rows);
    term_gestures(1);
    term_color(TERM_COLOR_LIGHT_GREY, TERM_COLOR_BLACK);
    term_clear(-1);
    measure();
    draw();

    for (;;) {
        int c = term_getchar();

        if (c == TERM_KEY_TAP) {
            int x, y;
            term_tap_pixels(&x, &y);
            if (y >= edit_rows * CELL_H + CONTROL_HEIGHT) continue;
            if (y >= edit_rows * CELL_H) {
                if (x >= quit_x() && x < quit_x() + BUTTON_WIDTH) c = TERM_KEY_CTRL_Q;
                else if (x >= save_x() && x < save_x() + BUTTON_WIDTH) c = TERM_KEY_CTRL_S;
                else continue;
            }
        }
        if (c == TERM_KEY_CTRL_Q) {
            if (!modified || quit_armed) break;
            quit_armed = 1;
            status_msg = "QUIT again to discard";
            draw();
            continue;
        }
        if (c == TERM_KEY_CTRL_S) {
            quit_armed = 0;
            save();
            draw();
            continue;
        }
        if (c == TERM_KEY_RESIZE) {
            /* Also clear the old bar's pixels beyond the last whole cell. */
            term_clear(-1);
            measure();
            ensure_scroll();
            draw();
            continue;
        }
        if (c < ' ' && c != '\b' && c != '\n' && c != '\t') continue;
        status_msg = 0;
        quit_armed = 0;
        switch (c) {
            case TERM_KEY_UP:
                if (cursor_y > 0) {
                    move_to_line(cursor_y - 1);
                }
                break;
            case TERM_KEY_DOWN:
                if (cursor_y < num_lines - 1) {
                    move_to_line(cursor_y + 1);
                }
                break;
            case TERM_KEY_PGUP: {
                int y = cursor_y > edit_rows ? cursor_y - edit_rows : 0;
                if (y != cursor_y) move_to_line(y);
                break;
            }
            case TERM_KEY_PGDN: {
                int y = cursor_y + edit_rows < num_lines ? cursor_y + edit_rows : num_lines - 1;
                if (y != cursor_y) move_to_line(y);
                break;
            }
            case TERM_KEY_SCROLL_UP:
                if (scroll_offset > 0) {
                    scroll_offset--;
                    if (cursor_y >= scroll_offset + edit_rows) {
                        move_to_line(scroll_offset + edit_rows - 1);
                    }
                }
                break;
            case TERM_KEY_SCROLL_DOWN:
                if (scroll_offset + edit_rows < num_lines) {
                    scroll_offset++;
                    if (cursor_y < scroll_offset) {
                        move_to_line(scroll_offset);
                    }
                }
                break;
            case TERM_KEY_LEFT:
                if (cursor_x > 0) {
                    int start = find_line_start(cursor_y);
                    do cursor_x--;
                    while (cursor_x > 0 && ((unsigned char)text[start + cursor_x] & 0xc0) == 0x80);
                } else if (cursor_y > 0) {
                    cursor_y--;
                    cursor_x = get_line_len(cursor_y);
                }
                desired_col = -1;
                break;
            case TERM_KEY_RIGHT: {
                int start = find_line_start(cursor_y);
                int len = find_line_end(start) - start;
                if (cursor_x < len) {
                    do cursor_x++;
                    while (cursor_x < len && ((unsigned char)text[start + cursor_x] & 0xc0) == 0x80);
                } else if (cursor_y < num_lines - 1) {
                    cursor_y++;
                    cursor_x = 0;
                }
                desired_col = -1;
                break;
            }
            case TERM_KEY_TAP: {
                /* The tapped cell, kept within the text. */
                int col, row;
                term_tap(&col, &row);
                if (col < 0) col = 0;
                if (row < 0) row = 0;
                cursor_y = scroll_offset + row < num_lines ? scroll_offset + row : num_lines - 1;
                if (cursor_y < 0) cursor_y = 0;
                int target_col = scroll_x + (col < scr_cols ? col : scr_cols - 1);
                if (target_col < 0) target_col = 0;
                int start = find_line_start(cursor_y);
                int len = find_line_end(start) - start;
                cursor_x = line_index_for_col(start, len, target_col);
                clamp_cursor_utf8();
                desired_col = -1;
                break;
            }
            case TERM_KEY_HOME:
                cursor_x = 0;
                desired_col = -1;
                break;
            case TERM_KEY_END:
                cursor_x = get_line_len(cursor_y);
                desired_col = -1;
                break;
            case TERM_KEY_DELETE:
                delete();
                desired_col = -1;
                break;
            case TERM_KEY_PASTE:
                paste_text();
                desired_col = -1;
                break;
            case '\b':
                backspace();
                desired_col = -1;
                break;
            default:
                if (c == '\n' || c == '\t' || (c >= 32 && c < 0x7F)) {
                    char ch = c;
                    insert_text(&ch, 1);
                    desired_col = -1;
                }
                break;
        }

        ensure_scroll();
        draw();
    }
    term_gestures(0);
    term_color(TERM_COLOR_LIGHT_GREY, TERM_COLOR_BLACK);
    term_clear(-1);
    return NULL;
}
