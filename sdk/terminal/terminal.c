/* The terminal (sos2/terminal.h) on a program's surface: 24 rows of 53 or
 * more cells, each 12 by 18 of the desktop's pixels at the surface's own
 * resolution, rounded to whole pixels, with a character of the desktop's
 * face (kernel/graphics.c), a line of which is as tall as the cell. A Shell
 * over Telnet uses a text stream instead. */
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sos2.h>
#include <sos2/system.h>
#include <sos2/terminal.h>
#include "../runtime/console.h"
#include "surface.h"

enum {
    /* The desktop's rows: USER_SURFACE_HEIGHT, signed. */
    DESKTOP_ROWS = USER_SURFACE_HEIGHT,
    ROWS = DESKTOP_ROWS / CELL_H,
    SAVED_ROWS = 1024,
    RING_ROWS = ROWS + SAVED_ROWS,
    CURSOR_H = 3,
    KEYS = 64,
    FRAME_US = 16000,
    /* The touch keyboard leaves this long after the last wait or poll for a key. */
    KEYBOARD_US = 500000,
    /* A finger that moves less than this far taps. */
    TAP_SLACK = 10,
};

static const uint32_t palette[16] = {
    0x000000, 0x0000aa, 0x00aa00, 0x00aaaa, 0xaa0000, 0xaa00aa, 0xaa5500, 0xaaaaaa,
    0x555555, 0x5555ff, 0x55ff55, 0x55ffff, 0xff5555, 0xff55ff, 0xffff55, 0xffffff,
};

/* The console's picture, cells and term_fill's pixels alike, and the
 * surface: the picture from the row view_row down, with the cursor. Both are
 * the surface's width by height pixels, ARGB so that every pixel is opaque.
 * The desktop's columns (term_display) spread over the width and its
 * USER_SURFACE_HEIGHT rows over the height; a cell is cell_w by cell_h. */
static uint32_t *canvas, *surface;
static struct framebuffer screen;
static int width, height, columns, cell_w, cell_h, cursor_h, cols;
/* The surface's rows in view, in the desktop's pixels as surface events
 * give them. */
static int viewport = DESKTOP_ROWS, view_row;
/* The damage not yet on the surface: canvas rows and columns, or everything. */
static int dirty_x0, dirty_y0, dirty_x1, dirty_y1;
static bool redraw, presented;
/* The rows the text has gone up since the surface was last presented, which
 * it follows with one scroll of all its rows (scroll, show). */
static int scrolled;

/* When col == cols, the row's last cell is filled and the next character
 * wraps. Backspace stops at line_start, the first row of a wrapped line. */
static int col, row, line_start;
static bool cursor_visible = true;
static int cursor_x = -1, cursor_y; /* where the surface shows the cursor, if anywhere */
static uint8_t fg = TERM_COLOR_LIGHT_GREY, bg = TERM_COLOR_BLACK;

static struct {
    int code, x, y;
} keys[KEYS];

static unsigned key_head, key_count;
/* Keep pasted text out of the fixed-size key queue. */
static char *paste;
static unsigned paste_at, paste_length;
/* The touch keyboard: asked for, or put away with its own HIDE key, which
 * holds until the next tap on the console. */
static bool keyboard_on, keyboard_refused, keyboard_unwanted;
static int shown; /* the rows the last surface event gave: 0 off the screen */
static bool running, gestures, editing, paging;
static bool console_output; /* standard output since the last wait for a key */
static uint64_t keys_wanted_at, pumped_at;
static int mouse_x, mouse_y, buttons;
static bool finger, moved;
static int press_x, press_y, drag_y, tap_x, tap_y;
int term_stop;
int sos2_console_testing;
int sos2_console_interactive;

/* Shell keeps a ring of text cells, including the live rows. Row zero is
 * the top of the canvas. Negative rows have scrolled off the top. */
struct cell {
    char c;
    uint8_t colors;
};
static struct {
    struct cell *cells;
    int first;  /* canvas row zero in the ring */
    int saved;  /* rows retained above the canvas */
    int offset; /* rows above the live view while paging */
} scrollback;

void term_scrollback(void) {
    if (width && !scrollback.cells) scrollback.cells = calloc(RING_ROWS * cols, sizeof(struct cell));
}

static struct cell *text_row(int y) {
    return scrollback.cells + ((scrollback.first + y + RING_ROWS) % RING_ROWS) * cols;
}

static void save_rows(int n) {
    scrollback.first = (scrollback.first + n) % RING_ROWS;
    scrollback.saved += n;
    if (scrollback.saved > SAVED_ROWS) scrollback.saved = SAVED_ROWS;
}

/* A Shell with no surface uses an 80 by 24 character terminal. Only this
 * renderer emits escapes. File contents and program output are plain text. */
static char output[512];
static unsigned used;

static void flush_output(void) {
    for (unsigned sent = 0; sent < used;) {
        int n = sos2_terminal_write(output + sent, used - sent);
        if (n < 0) _exit(1);
        if (!n) usleep(2000);
        sent += (unsigned)n;
    }
    used = 0;
}

static void send_byte(char c) {
    if (used == sizeof(output)) flush_output();
    output[used++] = c;
}

static void send_text(const char *s) {
    while (*s) send_byte(*s++);
}

/* Map the 16 VGA palette indices to ANSI SGR foreground codes (bg is +10). */
static const uint8_t ansi_sgr[16] = {
    30, 34, 32, 36, 31, 35, 33, 37,
    90, 94, 92, 96, 91, 95, 93, 97,
};

static void send_color(void) {
    if (fg == TERM_COLOR_LIGHT_GREY && bg == TERM_COLOR_BLACK) {
        send_text("\033[0m");
        return;
    }
    char text[24];
    if (bg == TERM_COLOR_BLACK) {
        snprintf(text, sizeof(text), "\033[0;%um", (unsigned)ansi_sgr[fg]);
    } else {
        snprintf(text, sizeof(text), "\033[0;%u;%um", (unsigned)ansi_sgr[fg],
                 (unsigned)ansi_sgr[bg] + 10u);
    }
    send_text(text);
}

static void position(int x, int y) {
    char text[32];
    snprintf(text, sizeof(text), "\033[%d;%dH", y + 1, x + 1);
    send_text(text);
}

static void write_cells(const char *s, int x, int y) {
    if (x < 0 || x >= cols || y < 0 || y >= ROWS) return;
    send_text("\0337");
    position(x, y);
    for (; *s && x < cols; ++s, ++x) send_byte(*s >= ' ' && *s <= '~' ? *s : ' ');
    send_text("\0338");
}

/* ANSI cursor keys. A sequence may arrive a byte at a time. */
static int terminal_key(uint8_t c) {
    static enum { PLAIN, ESCAPE, SEQUENCE } state;
    static unsigned number;
    static bool more;
    if (c == TERM_KEY_ESC) {
        if (state == ESCAPE) {
            state = PLAIN;
            return TERM_KEY_ESC;
        }
        state = ESCAPE;
        return 0;
    }
    if (c < 0x20 && state != PLAIN) {
        state = PLAIN;
        return c;
    }
    if (state == PLAIN) return c;
    if (state == ESCAPE) {
        state = c == '[' || c == 'O' ? SEQUENCE : PLAIN;
        number = 0;
        more = false;
        return 0;
    }
    if (c >= '0' && c <= '9') {
        if (!more && number < 100) number = number * 10 + c - '0';
        return 0;
    }
    if (c == ';') {
        more = true;
        return 0;
    }
    if (c >= 0x20 && c < 0x40) return 0;
    state = PLAIN;
    switch (c) {
        case 'A': return TERM_KEY_UP;
        case 'B': return TERM_KEY_DOWN;
        case 'C': return TERM_KEY_RIGHT;
        case 'D': return TERM_KEY_LEFT;
        case 'H': return TERM_KEY_HOME;
        case 'F': return TERM_KEY_END;
        case '~':
            switch (number) {
                case 1: case 7: return TERM_KEY_HOME;
                case 3: return TERM_KEY_DELETE;
                case 4: case 8: return TERM_KEY_END;
                case 5: return TERM_KEY_PGUP;
                case 6: return TERM_KEY_PGDN;
            }
    }
    return 0;
}

static uint64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
}

static void damage(int x, int y, int w, int h) {
    if (x < dirty_x0) dirty_x0 = x;
    if (y < dirty_y0) dirty_y0 = y;
    if (x + w > dirty_x1) dirty_x1 = x + w;
    if (y + h > dirty_y1) dirty_y1 = y + h;
}

/* The canvas's pixels x, y, w by h. */
static void fill(int x, int y, int w, int h, uint32_t rgb) {
    if (w <= 0 || h <= 0) return;
    if (x < 0) {
        w += x;
        x = 0;
    }
    if (y < 0) {
        h += y;
        y = 0;
    }
    if (w > width - x) w = width - x;
    if (h > height - y) h = height - y;
    if (w <= 0 || h <= 0) return;
    gfx_rect(&screen, x, y, w, h, 0xff000000 | rgb);
    damage(x, y, w, h);
}

/* The surface's pixels a coordinate of the desktop's, of units a side,
 * starts at: those whose nearest it is (sos2/graphics.h). */
static int to_pixels(int64_t v, int pixels, int units) {
    if (v <= 0) return 0;
    if (v >= units) return pixels;
    return (int)gfx_scaled_edge((uint32_t)v, (uint32_t)pixels, (uint32_t)units);
}

static void draw_cell(struct framebuffer *fb, int x, int y, struct cell cell) {
    gfx_rect(fb, x, y, cell_w, cell_h, 0xff000000 | palette[cell.colors >> 4]);
    if (cell.c > ' ' && cell.c <= '~')
        gfx_glyph(fb, x, y, cell_w, cell_h, cell.c, 0xff000000 | palette[cell.colors & 15]);
}

static void put(char c, int at_col, int at_row) {
    struct cell cell = {c, fg | (bg << 4)};
    if (scrollback.cells && !gestures) text_row(at_row)[at_col] = cell;
    draw_cell(&screen, at_col * cell_w, at_row * cell_h, cell);
    damage(at_col * cell_w, at_row * cell_h, cell_w, cell_h);
}

static void clear_cells(int x, int y, int rows) {
    if (!x && !y && rows == ROWS) {
        fill(0, 0, width, height, palette[bg]);
    } else {
        fill(x * cell_w, y * cell_h, (cols - x) * cell_w, cell_h, palette[bg]);
        if (rows > 1) fill(0, (y + 1) * cell_h, width, (rows - 1) * cell_h, palette[bg]);
    }
    if (!scrollback.cells || gestures) return;
    for (int i = 0; i < rows; ++i) {
        struct cell *line = text_row(y + i);
        for (int j = i ? 0 : x; j < cols; ++j) line[j] = (struct cell){0, bg << 4};
    }
}

/* The text a row up. The surface follows with one scroll of all its rows,
 * which the kernel makes by moving its first row (show): the damage and the
 * cursor shown go up with the text, and the rows from the new last one down,
 * which the scroll brings round from the top, are damaged. */
static void scroll(void) {
    if (scrollback.cells && !gestures) save_rows(1);
    memmove(canvas, canvas + cell_h * width, (size_t)((ROWS - 1) * cell_h) * (size_t)width * 4);
    scrolled += cell_h;
    if (dirty_y1 > cell_h) {
        dirty_y0 = dirty_y0 > cell_h ? dirty_y0 - cell_h : 0;
        dirty_y1 -= cell_h;
    } else {
        dirty_x0 = width;
        dirty_y0 = height;
        dirty_x1 = dirty_y1 = 0;
    }
    if (cursor_x >= 0 && (cursor_y -= cell_h) < view_row * cell_h) cursor_x = -1;
    damage(0, (ROWS - 1) * cell_h, width, height + view_row * cell_h - (ROWS - 1) * cell_h);
    clear_cells(0, ROWS - 1, 1);
}

static void emit(char c) {
    if (!width) {
        /* Keep track of unfinished lines for prompts on Telnet too. */
        if (c == '\n') {
            send_text("\r\n");
            col = 0;
        } else if (c == '\b') {
            send_text("\b \b");
            if (col) --col;
        } else {
            if (editing && col == cols) {
                send_text("\r\n");
                col = 0;
            }
            send_byte(c >= ' ' && c <= '~' ? c : ' ');
            if (col < cols) ++col;
        }
        return;
    }
    if (c == '\b') {
        if (col > 0 && col < cols) --col;
        else {
            if (col == 0) {
                if (row == line_start) return;
                --row;
            }
            col = cols - 1;
        }
        put(' ', col, row);
        return;
    }
    if (c == '\n' || col == cols) {
        col = 0;
        if (row + 1 < ROWS) ++row;
        else {
            scroll();
            if (line_start > 0) --line_start;
        }
        if (c == '\n') {
            line_start = row;
            return;
        }
    }
    put(c, col++, row);
}

int term_visible_rows(void) {
    if (!width) return ROWS;
    int rows = (int)((int64_t)viewport * height / DESKTOP_ROWS) / cell_h;
    return rows < 2 ? 2 : rows > ROWS ? ROWS : rows;
}

/* Render old output directly on the surface. The live canvas, prompt and
 * cursor stay in place and a full redraw restores them on return. */
static void show_page(void) {
    struct framebuffer page = screen;
    page.pixels = surface;
    gfx_rect(&page, 0, 0, width, height, 0xff000000);
    int first = view_row - scrollback.offset;
    for (int y = 0; y < ROWS && first + y < ROWS; ++y) {
        const struct cell *line = text_row(first + y);
        for (int x = 0; x < cols; ++x)
            if (line[x].c || line[x].colors)
                draw_cell(&page, x * cell_w, y * cell_h, line[x]);
    }
    (void)sos2_surface_present(surface, NULL, NULL, 0);
    redraw = false;
}

/* Bring the surface up to date: the rows in view, which follow the cursor
 * when the touch keyboard leaves room for only some, and the cursor, an
 * underline that is on the surface alone. */
static void show(void) {
    if (!width) {
        flush_output();
        return;
    }
    int visible = term_visible_rows(), top = view_row;
    if (visible == ROWS || gestures) top = 0; /* the editor fits itself to the rows in view */
    else if (cursor_visible) {
        if (row < top) top = row;
        if (row >= top + visible) top = row - visible + 1;
    }
    if (top > ROWS - visible) top = ROWS - visible;
    if (top != view_row) {
        /* Keep the same first line if the touch keyboard changes height. */
        if (scrollback.offset) {
            scrollback.offset += top - view_row;
            if (scrollback.offset < 0) scrollback.offset = 0;
        }
        view_row = top;
        redraw = true;
    }
    if (scrollback.offset) {
        if (redraw) show_page();
        return;
    }
    int x = cursor_visible ? (col < cols ? col : cols - 1) * cell_w : -1;
    int y = (row + 1) * cell_h - cursor_h;
    if (x != cursor_x || (x >= 0 && y != cursor_y)) {
        if (cursor_x >= 0) damage(cursor_x, cursor_y, cell_w, cursor_h);
        if (x >= 0) damage(x, y, cell_w, cursor_h);
        cursor_x = x;
        cursor_y = y;
    }
    if (scrolled >= height) redraw = true;
    if (redraw) {
        scrolled = 0;
        dirty_x0 = dirty_y0 = 0;
        dirty_x1 = width;
        dirty_y1 = height + view_row * cell_h;
    }
    if (dirty_x0 >= dirty_x1 || dirty_y0 >= dirty_y1) return;
    /* Canvas row y is surface row y - shift; below the canvas the surface is black. */
    int shift = view_row * cell_h, y0 = dirty_y0 - shift, y1 = dirty_y1 - shift;
    if (y0 < 0) y0 = 0;
    if (y1 > height) y1 = height;
    size_t bytes = (size_t)(dirty_x1 - dirty_x0) * 4;
    for (int sy = y0; sy < y1; ++sy) {
        uint32_t *out = surface + sy * width + dirty_x0;
        if (sy + shift < height) memcpy(out, canvas + (sy + shift) * width + dirty_x0, bytes);
        else
            for (int i = 0; i < dirty_x1 - dirty_x0; ++i) out[i] = 0xff000000;
    }
    if (cursor_x >= 0 && cursor_y - shift >= 0 && cursor_y - shift + cursor_h <= height)
        for (int i = 0; i < cursor_h; ++i)
            for (int j = 0; j < cell_w; ++j)
                surface[(cursor_y - shift + i) * width + cursor_x + j] = 0xff000000 | palette[fg];
    if (!presented) (void)sos2_surface_present(surface, 0, 0, 0);
    else if (y0 < y1) {
        struct user_surface_rect changed = {(uint32_t)dirty_x0, (uint32_t)y0,
                                            (uint32_t)(dirty_x1 - dirty_x0), (uint32_t)(y1 - y0)};
        struct user_surface_scroll up = {{0, 0, (uint32_t)width, (uint32_t)height}, 0, -scrolled};
        (void)sos2_surface_present(surface, scrolled ? &up : 0, &changed, 1);
    }
    presented = true;
    scrolled = 0;
    redraw = false;
    dirty_x0 = width;
    dirty_y0 = height;
    dirty_x1 = dirty_y1 = 0;
}

static void key(int code) {
    if (key_count == KEYS) return;
    unsigned at = (key_head + key_count++) % KEYS;
    keys[at].code = code;
    if (code == TERM_KEY_TAP) {
        keys[at].x = press_x;
        keys[at].y = press_y;
    }
}

/* A key's character on the US layout, or its TERM_KEY_ code, or 0. */
static int key_code(const struct user_event *event) {
    unsigned code = event->code;
    bool shift = event->modifiers & USER_KEY_SHIFT;
    if (event->modifiers & (USER_KEY_ALT | USER_KEY_META)) return 0;
    int c = 0;
    if (code >= 16 && code <= 25) c = "qwertyuiop"[code - 16];
    else if (code >= 30 && code <= 38) c = "asdfghjkl"[code - 30];
    else if (code >= 44 && code <= 50) c = "zxcvbnm"[code - 44];
    if (c) {
        if (c == 'v' && (event->modifiers & USER_KEY_CTRL)) return TERM_KEY_PASTE;
        if (event->modifiers & USER_KEY_CTRL) return c - 'a' + 1;
        return shift != !!(event->modifiers & USER_KEY_CAPS_LOCK) ? c - 'a' + 'A' : c;
    }
    if (event->modifiers & USER_KEY_CTRL) return 0;
    if (code >= 2 && code <= 11) return (shift ? "!@#$%^&*()" : "1234567890")[code - 2];

    static const struct {
        unsigned code;
        int plain, shifted;
    } others[] = {
        {12, '-', '_'},
        {13, '=', '+'},
        {26, '[', '{'},
        {27, ']', '}'},
        {39, ';', ':'},
        {40, '\'', '"'},
        {41, '`', '~'},
        {43, '\\', '|'},
        {51, ',', '<'},
        {52, '.', '>'},
        {53, '/', '?'},
        {57, ' ', ' '},
        {28, '\n', '\n'},
        {96, '\n', '\n'},
        {14, '\b', '\b'},
        {15, '\t', '\t'},
        {1, TERM_KEY_ESC, TERM_KEY_ESC},
        {103, TERM_KEY_UP, TERM_KEY_UP},
        {108, TERM_KEY_DOWN, TERM_KEY_DOWN},
        {105, TERM_KEY_LEFT, TERM_KEY_LEFT},
        {106, TERM_KEY_RIGHT, TERM_KEY_RIGHT},
        {102, TERM_KEY_HOME, TERM_KEY_HOME},
        {107, TERM_KEY_END, TERM_KEY_END},
        {104, TERM_KEY_PGUP, TERM_KEY_PGUP},
        {109, TERM_KEY_PGDN, TERM_KEY_PGDN},
        {111, TERM_KEY_DELETE, TERM_KEY_DELETE},
    };

    for (unsigned i = 0; i < sizeof(others) / sizeof(*others); ++i)
        if (code == others[i].code) return shift ? others[i].shifted : others[i].plain;
    return 0;
}

static void pointer(const struct user_event *event) {
    /* Events are in the desktop's pixels; view_row's shift is the canvas's. */
    mouse_x = event->x;
    mouse_y = event->y + (int)((int64_t)view_row * cell_h * DESKTOP_ROWS / height);
    if (event->flags & USER_EVENT_CANCEL) {
        buttons = 0;
        finger = false;
        return;
    }
    if (event->code == 1) {
        buttons = 1;
        finger = true;
        moved = false;
        press_x = event->x;
        press_y = drag_y = event->y;
        return;
    }
    /* Changing gesture mode cancels the tap but not the button release. */
    if (event->code == 2) buttons = 0;
    if (!finger) return;
    if (abs(event->x - press_x) > TAP_SLACK || abs(event->y - press_y) > TAP_SLACK) moved = true;
    if (gestures && moved)
        /* The text follows the finger: a row up (CELL_H of the desktop's
         * pixels) is a row further down the text. */
        for (; abs(event->y - drag_y) >= CELL_H; drag_y += event->y < drag_y ? -CELL_H : CELL_H)
            key(event->y < drag_y ? TERM_KEY_SCROLL_DOWN : TERM_KEY_SCROLL_UP);
    if (event->code == 2) {
        finger = false;
        if (!moved) {
            /* The keyboard comes back after the tap, which is for the rows
             * as they were laid out under the finger. */
            keyboard_refused = false;
            if (gestures || editing || scrollback.offset) key(TERM_KEY_TAP);
        } else if (paging && abs(event->y - press_y) >= CELL_H &&
                   abs(event->y - press_y) > abs(event->x - press_x))
            key(event->y < press_y ? TERM_KEY_PGDN : TERM_KEY_PGUP);
    }
}

static void handle(const struct user_event *event) {
    if (event->type == USER_EVENT_POINTER) pointer(event);
    else if (event->type == USER_EVENT_KEY && (event->flags & USER_EVENT_DOWN)) {
        int code = key_code(event);
        if (code == TERM_KEY_CTRL_C && running) term_stop = 1;
        else if (code) key(code);
    } else if (event->type == USER_EVENT_WHEEL) {
        if ((gestures || paging) && event->delta_y)
            key(event->delta_y < 0 ? TERM_KEY_SCROLL_DOWN : TERM_KEY_SCROLL_UP);
    } else if (event->type == USER_EVENT_FOCUS || event->type == USER_EVENT_RESET) {
        buttons = 0;
        finger = false;
    } else if (event->type == USER_EVENT_SURFACE) {
        /* The rows in view: none while the surface is off the screen. */
        int rows = event->y > DESKTOP_ROWS ? DESKTOP_ROWS : event->y,
            before = shown;
        shown = rows;
        if (rows <= 0) return;
        if (rows != viewport) {
            viewport = rows;
            if (gestures) key(TERM_KEY_RESIZE);
        }
        /* The keyboard's coming and going shows in the height alone: one
         * that goes while the surface stays in view was put away by hand,
         * and stays away until a tap. */
        if (rows < DESKTOP_ROWS) keyboard_refused = false;
        else if (keyboard_on && before > 0 && before < DESKTOP_ROWS)
            keyboard_refused = true;
        keyboard_on = rows < DESKTOP_ROWS;
    }
}

/* Read the waiting input, after waiting up to wait_us for some if none is
 * there. */
static void read_events(uint32_t wait_us) {
    if (!width) {
        flush_output();
        if (key_count == KEYS) return;
        uint8_t bytes[KEYS];
        int n = sos2_terminal_read(bytes, KEYS - key_count, wait_us);
        if (n < 0) _exit(1);
        for (int i = 0; i < n; ++i) {
            int code = terminal_key(bytes[i]);
            if (code == TERM_KEY_CTRL_C && running) term_stop = 1;
            else if (code) key(code);
        }
        return;
    }
    struct user_event events[16];
    int count = sos2_event_read(events, 16, wait_us);
    while (count > 0) {
        for (int i = 0; i < count; ++i) handle(&events[i]);
        count = count == 16 ? sos2_event_read(events, 16, 0) : 0;
    }
}

/* Read the waiting input, drop the touch keyboard nobody has wanted for a
 * while and show what changed. */
static void pump(void) {
    read_events(0);
    pumped_at = now_us();
    if (!width) return;
    if (keyboard_on && pumped_at - keys_wanted_at > KEYBOARD_US) {
        (void)sos2_surface_keyboard(0);
        keyboard_on = false;
    }
    show();
}

static void want_keys(void) {
    if (!width || keyboard_unwanted) return;
    keys_wanted_at = now_us();
    if (!keyboard_on && !keyboard_refused) {
        (void)sos2_surface_keyboard(1);
        keyboard_on = true;
    }
}

void term_touch_keyboard(int wanted) {
    keyboard_unwanted = !wanted;
    if (!wanted) keys_wanted_at = 0; /* the next pump puts it away */
}

void term_poll(void) {
    if (now_us() - pumped_at >= FRAME_US) pump();
}

void term_run(int on) {
    running = on;
    term_stop = 0;
}

/* A paste must never issue commands at a Shell or Rabbit2 prompt. Only
 * present the first line, with no Enter, escape sequences or control keys. */
static void paste_line(void) {
    int size = sos2_clipboard_read(NULL, 0);
    if (size <= 0) return;
    char *line = malloc(size);
    if (!line) return;
    int n = sos2_clipboard_read(line, size);
    if (n > size) n = 0; /* The clipboard grew between reads. */
    int i = 0;
    for (; i < n && line[i] != '\r' && line[i] != '\n'; ++i) {
        if (line[i] == '\t') line[i] = ' ';
        if ((unsigned char)line[i] < 32 || (unsigned char)line[i] > 126) {
            free(line);
            return;
        }
    }
    if (!i) {
        free(line);
        return;
    }
    paste = line;
    paste_at = 0;
    paste_length = i;
}

static int next_key(void) {
    while (!paste) {
        if (!key_count) return -1;
        int code = keys[key_head].code;
        if (code == TERM_KEY_TAP) {
            tap_x = keys[key_head].x;
            tap_y = keys[key_head].y;
        }
        key_head = (key_head + 1) % KEYS;
        --key_count;
        if (code != TERM_KEY_PASTE || gestures) return code;
        paste_line();
    }
    int code = paste[paste_at++];
    if (paste_at == paste_length) {
        free(paste);
        paste = NULL;
    }
    return code;
}

static int test_key(int empty) {
    unsigned char byte;
    return sos2_terminal_read(&byte, 1, 0) == 1 ? byte : empty;
}

int term_keyboard(void) {
    if (sos2_console_testing && !sos2_console_interactive) return test_key(-1);
    want_keys();
    term_poll();
    return next_key();
}

static int wait_key(void) {
    for (;;) {
        want_keys();
        if (!paste) pump();
        if (term_stop) return TERM_KEY_CTRL_C;
        int code = next_key();
        if (code >= 0) return code;
        read_events(USER_THREAD_WAIT_FOREVER);
    }
}

/* A raw read or term_getchar bypasses Newlib's flush of a line-buffered
 * prompt. Do this once per wait, leaving redirected output alone. */
static void begin_input(void) {
    if (!cols) term_start();
    if (isatty(STDOUT_FILENO)) fflush(stdout);
    console_output = false;
}

static int page_step(int code) {
    int half = term_visible_rows() / 2;
    int wheel = half < 3 ? half : 3;
    switch (code) {
        case TERM_KEY_PGUP: return -half;
        case TERM_KEY_PGDN: return half;
        case TERM_KEY_SCROLL_UP: return -wheel;
        case TERM_KEY_SCROLL_DOWN: return wheel;
        default: return 0;
    }
}

int term_getchar(void) {
    if (sos2_console_testing && !sos2_console_interactive) return test_key(TERM_KEY_CTRL_D);
    if (sos2_console_write) begin_input();
    if (!scrollback.cells || gestures) return wait_key();
    paging = true;
    for (;;) {
        int code = wait_key();
        int step = page_step(code);
        if (!step) {
            /* A tap on old text returns without moving the cursor. */
            if (scrollback.offset) {
                scrollback.offset = 0;
                redraw = true;
                if (code == TERM_KEY_TAP) continue;
            }
            paging = false;
            return code;
        }
        int offset = scrollback.offset - step;
        if (offset < 0) offset = 0;
        if (offset > scrollback.saved + view_row) offset = scrollback.saved + view_row;
        if (offset != scrollback.offset) {
            scrollback.offset = offset;
            redraw = true;
        }
    }
}

int term_mouse(int *x, int *y) {
    term_poll();
    *x = mouse_x;
    *y = mouse_y;
    return buttons;
}

void term_gestures(int enabled) {
    /* The full-screen file editor clears the canvas. Save the preceding
     * transcript and keep all editor contents out of scrollback. */
    if (enabled && !gestures && scrollback.cells) save_rows(row + (col != 0));
    gestures = enabled;
    finger = false;
}

/* A tap's pixel of the surface, pixels a side: the middle of those that its
 * pixel of the desktop's, units a side, covers. */
static int tap_pixel(int v, int pixels, int units) {
    return (int)((2 * (int64_t)v + 1) * pixels / (2 * (units ? units : 1)));
}

void term_tap(int *at_col, int *at_row) {
    int c = tap_pixel(tap_x, width, columns) / (cell_w ? cell_w : 1);
    int r = tap_pixel(tap_y, height, DESKTOP_ROWS) / (cell_h ? cell_h : 1);
    *at_col = c < 0 ? 0 : c;
    *at_row = r < 0 ? 0 : r;
}

void term_edit_mode(int enabled) {
    editing = enabled;
    finger = false;
}

void term_edit_tap(int *column, int *relative_row) {
    term_tap(column, relative_row);
    *relative_row += view_row - row;
}

void term_edit_move(int rows, int column, int erase) {
    col = column;
    if (!width) {
        char text[32];
        if (rows) {
            snprintf(text, sizeof(text), "\033[%d%c", abs(rows), rows < 0 ? 'A' : 'B');
            send_text(text);
        }
        snprintf(text, sizeof(text), "\033[%dG", column + 1);
        send_text(text);
        if (erase) send_text("\033[J");
        return;
    }
    row += rows;
    if (erase) clear_cells(col, row, erase);
}

void term_tap_pixels(int *x, int *y) {
    *x = tap_x;
    *y = tap_pixel(tap_y, height, DESKTOP_ROWS);
    if (cell_h) *y = (int)((int64_t)*y * CELL_H / cell_h);
}

/* As with term_fill, the next show() presents these pixels. */
struct framebuffer term_rows(int first, int count) {
    if (!width || first < 0 || first >= ROWS || count <= 0 || count > ROWS - first)
        return (struct framebuffer){0};
    struct framebuffer band = screen;
    band.pixels = canvas + first * cell_h * width;
    band.height = (uint32_t)(count * cell_h);
    band.columns = (uint32_t)columns;
    band.rows = (uint32_t)(count * CELL_H);
    damage(0, first * cell_h, width, count * cell_h);
    return band;
}

void term_size(int *width_cells, int *height_cells) {
    *width_cells = cols;
    *height_cells = ROWS;
}

void term_color(uint8_t new_fg, uint8_t new_bg) {
    uint8_t nf = new_fg & 15;
    uint8_t nb = new_bg & 15;
    if (!width && cols && (nf != fg || nb != bg)) {
        fg = nf;
        bg = nb;
        send_color();
        return;
    }
    fg = nf;
    bg = nb;
}

void term_cursor(int to_col, int to_row) {
    cursor_visible = to_col >= 0 && to_row >= 0;
    if (!cursor_visible) return;
    col = to_col < cols ? to_col : cols - 1;
    row = line_start = to_row < ROWS ? to_row : ROWS - 1;
    if (!width) position(col, row);
}

void term_clear(int at_row) {
    if (at_row >= ROWS) return;
    if (!width) {
        if (at_row < 0) {
            send_text("\033[2J\033[H");
            col = row = line_start = 0;
        } else {
            send_text("\0337");
            position(0, at_row);
            send_text("\033[2K\0338");
        }
        return;
    }
    if (at_row >= 0) {
        clear_cells(0, at_row, 1);
        if (line_start < at_row && at_row <= row) line_start = at_row;
        return;
    }
    clear_cells(0, 0, ROWS);
    col = row = line_start = 0;
}

void term_putchar(char c) {
    if (sos2_console_testing) sos2_terminal_write(&c, 1);
    if (!sos2_console_testing || (sos2_console_interactive && width)) emit(c);
}

void term_print(const char *s) {
    if (sos2_console_testing) {
        sos2_terminal_write(s, strlen(s));
        if (!sos2_console_interactive || !width) return;
    }
    while (*s) emit(*s++);
}

void term_prompt(const char *text) {
    if (col) term_putchar('\n');
    term_color(TERM_COLOR_WHITE, TERM_COLOR_BLACK);
    term_print(text);
    term_color(TERM_COLOR_LIGHT_GREY, TERM_COLOR_BLACK);
}

/* Positioned output leaves the cursor where it was. */
void term_putchar_at(char c, int at_col, int at_row) {
    if (sos2_console_testing && !sos2_console_interactive) {
        term_putchar(c);
        return;
    }
    if (!width) {
        char one[] = {c, 0};
        write_cells(one, at_col, at_row);
        return;
    }
    if (at_col >= 0 && at_col < cols && at_row >= 0 && at_row < ROWS) put(c, at_col, at_row);
}

void term_print_at(const char *s, int at_col, int at_row) {
    if (sos2_console_testing && !sos2_console_interactive) {
        term_print(s);
        return;
    }
    if (!width) {
        write_cells(s, at_col, at_row);
        return;
    }
    if (at_col < 0) return;
    for (; *s && at_col < cols; ++s, ++at_col) term_putchar_at(*s, at_col, at_row);
}

void term_display(int *width_pixels, int *height_pixels) {
    *width_pixels = columns;
    *height_pixels = width ? DESKTOP_ROWS : 0;
}

void term_fill(int x, int y, int w, int h, uint32_t rgb) {
    if (w <= 0 || h <= 0) return;
    int x0 = to_pixels(x, width, columns), y0 = to_pixels(y, height, DESKTOP_ROWS);
    int x1 = to_pixels((int64_t)x + w, width, columns),
        y1 = to_pixels((int64_t)y + h, height, DESKTOP_ROWS);
    fill(x0, y0, x1 - x0, y1 - y0, rgb & 0xffffff);
}

void term_start(void) {
    const struct user_start *start = sos2_start();
    width = (int)start->surface_width;
    height = (int)start->surface_height;
    /* The surface's size is the boot's: a start again keeps the buffers. */
    if (width && !surface) {
        size_t bytes = (size_t)width * (size_t)height * 4;
        canvas = malloc(bytes);
        surface = canvas ? malloc(bytes) : 0;
        if (!surface) {
            free(canvas);
            canvas = 0;
        }
    }
    if (!surface) width = 0;
    if (!width) {
        static bool flush_registered;
        cols = 80;
        if (!flush_registered) {
            flush_registered = true;
            atexit(flush_output);
        }
        return;
    }
    columns = (int)gfx_layout_columns((uint32_t)width, (uint32_t)height, DESKTOP_ROWS);
    /* The desktop's cell in whole pixels: as tall as ROWS of them fit, and
     * a character of the face wide (gfx_glyph_width). */
    cell_h = height / ROWS;
    cell_w = gfx_glyph_width(cell_h);
    cursor_h = (CURSOR_H * cell_h + CELL_H / 2) / CELL_H;
    cols = width / cell_w;
    screen = (struct framebuffer){.pixels = canvas,
                                  .width = (uint32_t)width,
                                  .height = (uint32_t)height,
                                  .stride = (uint32_t)width * 4,
                                  .format = PIXEL_ARGB8888};
    redraw = true;
    term_clear(-1);
}

/* A C app can use stdio alone, alongside term_* calls, or never use the
 * terminal at all. Leave its surface alone until the first console I/O. */
static int console_write(const void *buffer, size_t length) {
    if (sos2_console_testing) {
        int count = sos2_terminal_write(buffer, length);
        if (!sos2_console_interactive) return count;
    }
    if (!cols) term_start();
    const char *bytes = buffer;
    for (size_t i = 0; i < length; ++i) {
        if (bytes[i] == '\r') {
            col = 0;
            if (!width) send_byte('\r');
        } else emit(bytes[i]);
    }
    show();
    console_output = true;
    return (int)length;
}

static int read_line(char *line, size_t capacity) {
    begin_input();
    size_t n = 0;
    while (n < capacity) {
        int key = wait_key();
        if (key == TERM_KEY_CTRL_D) break;
        if (key == TERM_KEY_CTRL_C) {
            term_print("^C\n");
            show();
            errno = EINTR;
            return -1;
        }
        if (key == TERM_KEY_BACKSPACE) {
            if (n) {
                --n;
                emit('\b');
            }
        } else if (key == TERM_KEY_ENTER || key == '\t' || (key >= ' ' && key <= '~')) {
            line[n++] = (char)key;
            emit((char)key);
            if (key == TERM_KEY_ENTER) break;
        }
    }
    show();
    return (int)n;
}

/* Edit and echo a whole line even for a one-byte read. Short reads leave
 * the rest here for the next call. */
static int console_read(void *buffer, size_t length) {
    if (sos2_console_testing && !sos2_console_interactive) return sos2_terminal_read(buffer, length, 0);
    static char line[4096];
    static size_t at, end;
    if (at == end) {
        int count = read_line(line, sizeof(line));
        if (count <= 0) return count;
        at = 0;
        end = count;
    }
    if (length > end - at) length = end - at;
    memcpy(buffer, line + at, length);
    at += length;
    return (int)length;
}

/* Newlib calls exit handlers before flushing its streams. Keep a final
 * result visible, as Rabbit2 does, unless the app already waited for a key. */
static void console_finish(void) {
    fflush(NULL);
    if (console_output) wait_key();
}

void sos2_console_init(void) {
    sos2_console_read = console_read;
    sos2_console_write = console_write;
    if (sos2_console_testing) {
        /* A trap or watchdog stop does not run exit handlers. */
        setbuf(stdout, NULL);
        setbuf(stderr, NULL);
        return;
    }
    atexit(console_finish);
}
