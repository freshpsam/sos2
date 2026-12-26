/* Shell's editor. Tap the text to move the cursor, or a shortcut to use it
 * without a Ctrl key. */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sos2/desktop_ui.h>
#include <sos2/terminal.h>
#include "terminal/surface.h"
#include "shell.h"

#define TEXT_SIZE 32768 /* editor capacity, independent of filesystem */
#define MAX_COLS  256   /* upper bound for the visible-line buffer */
#define TAB_WIDTH 4     /* tab stops every 4 columns (1 to 4 spaces) */
/* The rows in view, which the touch keyboard changes: the text's, then the
 * status bar's. */
static int scr_cols, edit_rows;
static int screen_width;

static char text[TEXT_SIZE + 1]; /* one extra byte detects an oversized file while reading */
static uint8_t colors[TEXT_SIZE]; /* each byte's, up to the last line drawn */
static int text_len;
static int num_lines;
static int use_crlf;
static int cursor_x;
static int cursor_y;
static int desired_col;   /* visual column kept across vertical moves, or -1 */
static int scroll_offset;
static int scroll_x;      /* leftmost visible display column */

static const char *filename;
static int modified;
static const char *status_msg;
static int quit_armed;

static enum syntax {
    SYN_NONE,
    SYN_C,
    SYN_RA2,
    SYN_JSON,
} syntax;

enum {
    HL_NORMAL  = TERM_COLOR_LIGHT_GREY,
    HL_COMMENT = TERM_COLOR_CYAN,
    HL_KEYWORD = TERM_COLOR_YELLOW,
    HL_TYPE    = TERM_COLOR_LIGHT_CYAN,
    HL_STRING  = TERM_COLOR_LIGHT_GREEN,
    HL_NUMBER  = TERM_COLOR_LIGHT_MAGENTA,
    HL_PREPROC = TERM_COLOR_LIGHT_RED,
};

static void buf_delete(int pos, int length) {
    memmove(&text[pos], &text[pos + length], text_len - pos - length);
    text_len -= length;
    /* A formerly lone CR can become part of the following newline. */
    if (cursor_x > 0 && pos > 0 && pos < text_len && text[pos - 1] == '\r' && text[pos] == '\n')
        cursor_x--;
    modified = 1;
}

static int newline_size(int pos) {
    if (pos < text_len && text[pos] == '\n') return 1;
    return pos + 1 < text_len && text[pos] == '\r' && text[pos + 1] == '\n' ? 2 : 0;
}

/* Return the newline or end of the buffer after pos. */
static int find_line_end(int pos) {
    int start = pos;
    while (pos < text_len && text[pos] != '\n') pos++;
    return pos < text_len && pos > start && text[pos - 1] == '\r' ? pos - 1 : pos;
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
static int char_width(char c, int col) { return c == '\t' ? TAB_WIDTH - col % TAB_WIDTH : 1; }

/* Current cursor display column (0-based). */
static int cursor_col(void) {
    int start = find_line_start(cursor_y), col = 0;
    for (int i = 0; i < cursor_x; i++) col += char_width(text[start + i], col);
    return col;
}

/* Whether the byte at pos continues a UTF-8 character. */
static bool inside_char(int pos) { return pos < text_len && (text[pos] & 0xc0) == 0x80; }

static int char_size(int pos) {
    int size = 1;
    while (inside_char(pos + size)) size++;
    return size;
}

/* Move the cursor to the start of the character before it on its line. */
static void step_back(void) {
    int start = find_line_start(cursor_y);
    do cursor_x--;
    while (cursor_x > 0 && inside_char(start + cursor_x));
}

/* Move the cursor to a display column of its line, or to the line's end. */
static void cursor_to_col(int target) {
    int start = find_line_start(cursor_y), length = find_line_end(start) - start, col = 0;
    for (cursor_x = 0; cursor_x < length; cursor_x++) {
        col += char_width(text[start + cursor_x], col);
        if (col > target) break;
    }
    while (cursor_x > 0 && inside_char(start + cursor_x)) cursor_x--;
}

static enum syntax detect_syntax(const char *path) {
    static const struct {
        const char *extension;
        enum syntax syntax;
    } known[] = {{".c", SYN_C},   {".h", SYN_C},     {".cc", SYN_C},     {".cpp", SYN_C},
                 {".hpp", SYN_C}, {".ra2", SYN_RA2}, {".json", SYN_JSON}};
    const char *slash = strrchr(path, '/'), *dot = strrchr(slash ? slash : path, '.');
    for (size_t i = 0; dot && i < sizeof(known) / sizeof(*known); i++)
        if (!strcasecmp(dot, known[i].extension)) return known[i].syntax;
    return SYN_NONE;
}

static uint8_t classify_word(const char *word, int length) {
    static const struct {
        enum syntax syntax;
        uint8_t color;
        const char *words; /* each with a space on both sides */
    } lists[] = {
        {SYN_C, HL_KEYWORD,
         " auto break case const continue default do else enum extern for goto if inline register "
         "restrict return sizeof static struct switch typedef union volatile while _Alignas "
         "_Alignof _Atomic _Generic _Noreturn _Static_assert _Thread_local "},
        {SYN_C, HL_TYPE,
         " bool char double float int long short signed unsigned void _Bool size_t ssize_t "
         "ptrdiff_t intptr_t uintptr_t int8_t int16_t int32_t int64_t uint8_t uint16_t uint32_t "
         "uint64_t FILE "},
        {SYN_C, HL_NUMBER, " true false NULL "},
        {SYN_RA2, HL_KEYWORD, " func var if else while for in break continue return import "},
        {SYN_RA2, HL_TYPE, " int float str vec2 vec3 vec4 "},
        {SYN_RA2, HL_NUMBER, " true false nil "},
        {SYN_JSON, HL_NUMBER, " true false null "},
    };
    char spaced[24];
    if (snprintf(spaced, sizeof(spaced), " %.*s ", length, word) >= (int)sizeof(spaced))
        return HL_NORMAL;
    for (size_t i = 0; i < sizeof(lists) / sizeof(*lists); i++)
        if (lists[i].syntax == syntax && strstr(lists[i].words, spaced)) return lists[i].color;
    return HL_NORMAL;
}

static int is_word(int c) { return isalnum(c) || c == '_'; }
static int is_binary(int c) { return c == '0' || c == '1'; }
static int is_suffix(int c) { return c && strchr("uUlLfF", c); }

static int skip(int pos, int end, int (*is)(int)) {
    while (pos < end && is((unsigned char)text[pos])) pos++;
    return pos;
}

static int skip_exponent(int pos, int end, char mark) {
    if (pos >= end || tolower((unsigned char)text[pos]) != mark) return pos;
    int digits = pos + 1;
    if (digits < end && (text[digits] == '+' || text[digits] == '-')) digits++;
    int stop = skip(digits, end, isdigit);
    return stop > digits ? stop : pos;
}

static int skip_number(int pos, int end) {
    if (text[pos] == '-') pos++;
    int base = syntax != SYN_JSON && text[pos] == '0' && pos + 1 < end
                   ? tolower((unsigned char)text[pos + 1]) : 0;
    if (base == 'b') pos = skip(pos + 2, end, is_binary);
    else {
        int (*is_digit)(int) = base == 'x' ? isxdigit : isdigit;
        pos = skip(base == 'x' ? pos + 2 : pos, end, is_digit);
        if (pos < end && text[pos] == '.') pos = skip(pos + 1, end, is_digit);
        pos = skip_exponent(pos, end, base == 'x' ? 'p' : 'e');
    }
    if (syntax == SYN_C) return skip(pos, end, is_suffix);
    return syntax == SYN_RA2 && pos < end && text[pos] == 'f' ? pos + 1 : pos;
}

/* Colors the line text[pos .. end). *comment: whether a C comment goes on
 * from the line before, and then into the next. */
static void highlight(int pos, int end, bool *comment) {
    bool line_start = true, include = false;
    for (int stop; pos < end; pos = stop) {
        char c = text[pos], next = pos + 1 < end ? text[pos + 1] : 0;
        uint8_t color = HL_NORMAL;
        stop = pos + 1;
        if (syntax == SYN_NONE) stop = end;
        else if (!*comment && isblank((unsigned char)c)) stop = skip(stop, end, isblank);
        else {
            bool directive = syntax == SYN_C && line_start && c == '#', path = include && c == '<';
            line_start = include = false;
            if (*comment || (syntax == SYN_C && c == '/' && next == '*')) {
                color = HL_COMMENT;
                stop = *comment ? pos : pos + 2;
                for (*comment = true; stop < end && *comment; stop++)
                    if (stop + 1 < end && text[stop] == '*' && text[stop + 1] == '/') {
                        *comment = false;
                        stop++;
                    }
            } else if (directive) {
                color = HL_PREPROC;
                int word = skip(stop, end, isblank);
                stop = skip(word, end, is_word);
                include = stop - word == 7 && !memcmp(&text[word], "include", 7);
            } else if (path) {
                color = HL_STRING;
                while (stop < end && text[stop - 1] != '>') stop++;
            } else if ((syntax == SYN_C && c == '/' && next == '/') ||
                       (syntax == SYN_RA2 && c == '#')) {
                color = HL_COMMENT;
                stop = end;
            } else if (c == '"' || (syntax == SYN_C && c == '\'')) {
                while (stop < end && text[stop] != c)
                    stop += text[stop] == '\\' && stop + 1 < end ? 2 : 1;
                if (stop < end) stop++;
                int after = skip(stop, end, isblank);
                bool key = syntax == SYN_JSON && after < end && text[after] == ':';
                color = key ? HL_TYPE : HL_STRING;
            } else if (isdigit((unsigned char)c) ||
                       (c == (syntax == SYN_JSON ? '-' : '.') && isdigit((unsigned char)next))) {
                color = HL_NUMBER;
                stop = skip_number(pos, end);
            } else if (is_word((unsigned char)c)) {
                stop = skip(stop, end, is_word);
                color = classify_word(&text[pos], stop - pos);
            }
        }
        memset(&colors[pos], color, stop - pos);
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
    const char *slash = strrchr(filename, '/');
    const char *title = status_msg ? status_msg : slash ? slash + 1 : filename;
    if (screen_width) {
        struct framebuffer bar = term_rows(edit_rows, STATUS_ROWS);
        int room = save_x() - DESKTOP_SPACE - DESKTOP_MARGIN;
        gfx_rect(&bar, 0, 0, screen_width, CONTROL_HEIGHT, DESKTOP_BACKGROUND);
        gfx_text_within(&bar, DESKTOP_MARGIN, DESKTOP_TITLE_OFFSET, title, DESKTOP_SCALE,
                        DESKTOP_TEXT, room);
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
    snprintf(shown, sizeof(shown), "%.*s", pcol - 2, title);
    term_clear(edit_rows);
    term_print_at(shown, 1, edit_rows);
    int mcol = 2 + (int)strlen(shown);
    if (!status_msg && modified && mcol + 10 < pcol)
        term_print_at("[modified]", mcol, edit_rows);
    term_print_at(pos, pcol, edit_rows);
    term_print_at(shortcuts, right, edit_rows);
}

/* Draw the line text[pos .. end) from column scroll_x on, colored. */
static void draw_line(int row, int pos, int end) {
    char cells[MAX_COLS + 1];
    uint8_t shown[MAX_COLS];
    int count = 0;
    for (int col = 0; pos < end && count < scr_cols; pos++)
        for (int width = char_width(text[pos], col); width && count < scr_cols; width--, col++)
            if (col >= scroll_x) {
                cells[count] = text[pos] == '\t' ? ' ' : text[pos];
                shown[count++] = colors[pos];
            }
    term_color(HL_NORMAL, TERM_COLOR_BLACK);
    term_clear(row);
    for (int start = 0, stop = 0; start < count; start = stop) {
        while (stop < count && shown[stop] == shown[start]) stop++;
        char next = cells[stop];
        cells[stop] = '\0';
        term_color(shown[start], TERM_COLOR_BLACK);
        term_print_at(&cells[start], start, row);
        cells[stop] = next;
    }
}

static void draw(void) {
    bool comment = false;
    for (int y = 0, pos = 0; y < scroll_offset + edit_rows; y++) {
        int end = find_line_end(pos);
        highlight(pos, end, &comment);
        if (y >= scroll_offset) draw_line(y - scroll_offset, pos, end);
        pos = end + newline_size(end);
    }
    term_color(HL_NORMAL, TERM_COLOR_BLACK);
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
        else if (iscntrl(c) && c != '\t') {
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
        } else cursor_x++;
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

static void backspace(void) {
    if (cursor_x > 0) {
        int start = find_line_start(cursor_y), end = cursor_x;
        step_back();
        buf_delete(start + cursor_x, end - cursor_x);
    } else if (cursor_y > 0) {
        int start = find_line_start(--cursor_y), end = find_line_end(start);
        cursor_x = end - start;
        buf_delete(end, newline_size(end));
        num_lines--;
    }
}

static void delete(void) {
    int pos = find_line_start(cursor_y) + cursor_x;
    if (pos == text_len) return;
    int newline = newline_size(pos);
    if (newline) num_lines--;
    buf_delete(pos, newline ? newline : char_size(pos));
}

static void save(void) {
    bool saved = save_text(filename, text, (size_t)text_len);
    if (saved) modified = 0;
    status_msg = saved ? "Saved" : "Save failed";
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
    text_len = n;
    num_lines = 1;
    for (int i = 0; i < n; i++) {
        unsigned char c = text[i];
        if (iscntrl(c) && c != '\t' && c != '\n' && c != '\r') return "Not a text file";
        if (c == '\n' && num_lines++ == 1) use_crlf = i > 0 && text[i - 1] == '\r';
    }
    return NULL;
}

static void ensure_scroll(void) {
    if (cursor_y < scroll_offset) scroll_offset = cursor_y;
    if (cursor_y >= scroll_offset + edit_rows) scroll_offset = cursor_y - edit_rows + 1;
    int col = cursor_col();
    if (col < scroll_x) scroll_x = col;
    if (col >= scroll_x + scr_cols) scroll_x = col - scr_cols + 1;
}

/* The console's width and the rows in view, less the status bar's. */
static void measure(void) {
    int scr_rows;
    term_size(&scr_cols, &scr_rows);
    if (scr_cols > MAX_COLS) scr_cols = MAX_COLS;
    edit_rows = term_visible_rows() - (screen_width ? STATUS_ROWS : 1);
    if (edit_rows < 1) edit_rows = 1;
}

/* The next key that means something here, a tap on a button being its shortcut. */
static int next_key(void) {
    for (;;) {
        int c = term_getchar(), x, y;
        if (c == TERM_KEY_TAP) {
            term_tap_pixels(&x, &y);
            y -= edit_rows * CELL_H;
            if (y < 0) return c;
            if (y >= CONTROL_HEIGHT) continue;
            if (x >= quit_x() && x < quit_x() + BUTTON_WIDTH) return TERM_KEY_CTRL_Q;
            if (x >= save_x() && x < save_x() + BUTTON_WIDTH) return TERM_KEY_CTRL_S;
        } else if (c >= ' ' || c == '\b' || c == '\n' || c == '\t' || c == TERM_KEY_CTRL_Q ||
                   c == TERM_KEY_CTRL_S) return c;
    }
}

/* Move to another line, if y is one, near the column where such moves began. */
static void move_to_line(int y) {
    if (y >= num_lines) y = num_lines - 1;
    if (y < 0) y = 0;
    if (y == cursor_y) return;
    if (desired_col < 0) desired_col = cursor_col();
    cursor_y = y;
    cursor_to_col(desired_col);
}

/* A key that moves by lines. Returns whether it was one. */
static bool move_lines(int c) {
    switch (c) {
        case TERM_KEY_UP: move_to_line(cursor_y - 1); return true;
        case TERM_KEY_DOWN: move_to_line(cursor_y + 1); return true;
        case TERM_KEY_PGUP: move_to_line(cursor_y - edit_rows); return true;
        case TERM_KEY_PGDN: move_to_line(cursor_y + edit_rows); return true;
        case TERM_KEY_SCROLL_UP:
            if (scroll_offset > 0 && cursor_y >= --scroll_offset + edit_rows)
                move_to_line(scroll_offset + edit_rows - 1);
            return true;
        case TERM_KEY_SCROLL_DOWN:
            if (scroll_offset + edit_rows < num_lines && cursor_y < ++scroll_offset)
                move_to_line(scroll_offset);
            return true;
        default: return false;
    }
}

static void edit_key(int c) {
    switch (c) {
        case TERM_KEY_LEFT:
            if (cursor_x > 0) step_back();
            else if (cursor_y > 0) cursor_x = get_line_len(--cursor_y);
            break;
        case TERM_KEY_RIGHT:
            if (cursor_x < get_line_len(cursor_y))
                cursor_x += char_size(find_line_start(cursor_y) + cursor_x);
            else if (cursor_y < num_lines - 1) {
                cursor_y++;
                cursor_x = 0;
            }
            break;
        case TERM_KEY_TAP: {
            int col, row;
            term_tap(&col, &row);
            cursor_y = scroll_offset + row < num_lines ? scroll_offset + row : num_lines - 1;
            cursor_to_col(scroll_x + (col < scr_cols ? col : scr_cols - 1));
            break;
        }
        case TERM_KEY_HOME: cursor_x = 0; break;
        case TERM_KEY_END: cursor_x = get_line_len(cursor_y); break;
        case TERM_KEY_DELETE: delete(); break;
        case TERM_KEY_PASTE: paste_text(); break;
        case '\b': backspace(); break;
        default:
            if (c == '\n' || c == '\t' || (c >= 32 && c < 0x7F)) insert_text(&(char){c}, 1);
    }
    desired_col = -1;
}

const char *edit_file(const char *path) {
    filename = path;
    syntax = detect_syntax(path);
    cursor_x = cursor_y = scroll_offset = scroll_x = 0;
    desired_col = -1;
    use_crlf = modified = quit_armed = 0;
    status_msg = 0;
    struct stat info;
    if (stat(filename, &info) || !S_ISREG(info.st_mode)) return "Not a file";
    const char *problem = load();
    if (problem) return problem;

    int rows;
    term_display(&screen_width, &rows);
    term_gestures(1);
    term_color(HL_NORMAL, TERM_COLOR_BLACK);
    term_clear(-1);
    measure();
    for (;;) {
        draw();
        int c = next_key();
        if (c == TERM_KEY_CTRL_Q) {
            if (!modified || quit_armed) break;
            quit_armed = 1;
            status_msg = "QUIT again to discard";
        } else if (c == TERM_KEY_CTRL_S) {
            quit_armed = 0;
            save();
        } else {
            if (c == TERM_KEY_RESIZE) {
                /* Also clear the old bar's pixels beyond the last whole cell. */
                term_clear(-1);
                measure();
            } else {
                status_msg = 0;
                quit_armed = 0;
                if (!move_lines(c)) edit_key(c);
            }
            ensure_scroll();
        }
    }
    term_gestures(0);
    term_color(HL_NORMAL, TERM_COLOR_BLACK);
    term_clear(-1);
    return NULL;
}
