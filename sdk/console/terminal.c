/* The terminal (sos2/terminal.h) on a program's page surface: a console of 12 by
 * 18 pixel cells in the desktop's 5x7 font (kernel/graphics.c) at twice its
 * size, 24 rows of 67 or more. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <sos2/network.h>
#include <sos2/services.h>
#include "graphics.h"
#include <sos2/terminal.h>

enum {
    HEIGHT = WEB_HEIGHT,
    CELL_W = 12,
    CELL_H = 18,
    ROWS = HEIGHT / CELL_H,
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

/* The console's picture, cells and fill()'s pixels alike, and the surface:
 * the picture from the row view_row down, with the cursor. Both are ARGB so
 * that every pixel is opaque. */
static uint32_t canvas[WEB_WIDTH_MAX * HEIGHT], surface[WEB_WIDTH_MAX * HEIGHT];
static struct framebuffer screen;
static int width, cols, viewport = HEIGHT, view_row;
/* The damage not yet on the surface: canvas rows and columns, or everything. */
static int dirty_x0, dirty_y0, dirty_x1, dirty_y1;
static bool redraw, presented;

/* When col == cols, the row's last cell is filled and the next character
 * wraps. Backspace stops at line_start, the first row of a wrapped line. */
static int col, row, line_start;
static bool cursor_visible = true;
static int cursor_x = -1, cursor_y; /* where the surface shows the cursor, if anywhere */
static uint8_t fg = COLOR_LIGHT_GREY, bg = COLOR_BLACK;

static struct {
    int code, col, row;
} keys[KEYS];
static unsigned key_head, key_count;
/* The touch keyboard: asked for, or put away with its own HIDE key, which
 * holds until the next tap on the console. */
static bool keyboard_on, keyboard_refused, keyboard_unwanted;
static bool running, gestures;
static uint64_t keys_wanted_at, pumped_at;
static int mouse_x, mouse_y, buttons;
static bool finger, moved;
static int press_x, press_y, drag_y, tap_col, tap_row;
int term_stop;

static uint64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
}

static void nap(uint64_t us) {
    struct timespec pause = {0, (long)us * 1000};
    nanosleep(&pause, 0);
}

static void damage(int x, int y, int w, int h) {
    if (x < dirty_x0) dirty_x0 = x;
    if (y < dirty_y0) dirty_y0 = y;
    if (x + w > dirty_x1) dirty_x1 = x + w;
    if (y + h > dirty_y1) dirty_y1 = y + h;
}

static void fill(int x, int y, int w, int h, uint32_t rgb) {
    if (x < 0) {
        w += x;
        x = 0;
    }
    if (y < 0) {
        h += y;
        y = 0;
    }
    if (w > width - x) w = width - x;
    if (h > HEIGHT - y) h = HEIGHT - y;
    if (w <= 0 || h <= 0) return;
    gfx_rect(&screen, x, y, w, h, 0xff000000 | rgb);
    damage(x, y, w, h);
}

static void put(char c, int at_col, int at_row) {
    char one[2] = {c, 0};
    fill(at_col * CELL_W, at_row * CELL_H, CELL_W, CELL_H, palette[bg]);
    if (c > ' ' && c <= '~')
        gfx_text(&screen, at_col * CELL_W + 1, at_row * CELL_H + 1, one, 2,
                 0xff000000 | palette[fg]);
}

static void clear_row(int at_row) { fill(0, at_row * CELL_H, cols * CELL_W, CELL_H, palette[bg]); }

static void scroll(void) {
    for (int y = 0; y < (ROWS - 1) * CELL_H; ++y)
        memmove(canvas + y * width, canvas + (y + CELL_H) * width, (size_t)(cols * CELL_W) * 4);
    damage(0, 0, cols * CELL_W, HEIGHT);
    clear_row(ROWS - 1);
}

static void emit(char c) {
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
    int rows = viewport / CELL_H;
    return rows < 2 ? 2 : rows > ROWS ? ROWS : rows;
}

/* Bring the surface up to date: the rows in view, which follow the cursor
 * when the touch keyboard leaves room for only some, and the cursor, an
 * underline that is on the surface alone. */
static void show(void) {
    int visible = term_visible_rows(), top = view_row;
    if (visible == ROWS || gestures) top = 0; /* the editor fits itself to the rows in view */
    else if (cursor_visible) {
        if (row < top) top = row;
        if (row >= top + visible) top = row - visible + 1;
    }
    if (top > ROWS - visible) top = ROWS - visible;
    if (top != view_row) {
        view_row = top;
        redraw = true;
    }
    int x = cursor_visible ? (col < cols ? col : cols - 1) * CELL_W : -1;
    int y = (row + 1) * CELL_H - CURSOR_H;
    if (x != cursor_x || (x >= 0 && y != cursor_y)) {
        if (cursor_x >= 0) damage(cursor_x, cursor_y, CELL_W, CURSOR_H);
        if (x >= 0) damage(x, y, CELL_W, CURSOR_H);
        cursor_x = x;
        cursor_y = y;
    }
    if (redraw) {
        dirty_x0 = dirty_y0 = 0;
        dirty_x1 = width;
        dirty_y1 = HEIGHT + view_row * CELL_H;
    }
    if (dirty_x0 >= dirty_x1 || dirty_y0 >= dirty_y1) return;
    /* Canvas row y is surface row y - shift; below the canvas the surface is black. */
    int shift = view_row * CELL_H, y0 = dirty_y0 - shift, y1 = dirty_y1 - shift;
    if (y0 < 0) y0 = 0;
    if (y1 > HEIGHT) y1 = HEIGHT;
    size_t bytes = (size_t)(dirty_x1 - dirty_x0) * 4;
    for (int sy = y0; sy < y1; ++sy) {
        uint32_t *out = surface + sy * width + dirty_x0;
        if (sy + shift < HEIGHT) memcpy(out, canvas + (sy + shift) * width + dirty_x0, bytes);
        else
            for (int i = 0; i < dirty_x1 - dirty_x0; ++i) out[i] = 0xff000000;
    }
    if (cursor_x >= 0 && cursor_y - shift >= 0 && cursor_y - shift + CURSOR_H <= HEIGHT)
        for (int i = 0; i < CURSOR_H; ++i)
            for (int j = 0; j < CELL_W; ++j)
                surface[(cursor_y - shift + i) * width + cursor_x + j] = 0xff000000 | palette[fg];
    if (!presented) (void)sos2_present(surface, (uint32_t)width * HEIGHT * 4);
    else if (y0 < y1)
        (void)sos2_present_damage(surface, (unsigned)dirty_x0, (unsigned)y0,
                                  (unsigned)(dirty_x1 - dirty_x0), (unsigned)(y1 - y0));
    presented = true;
    redraw = false;
    dirty_x0 = width;
    dirty_y0 = HEIGHT;
    dirty_x1 = dirty_y1 = 0;
}

static void key(int code) {
    if (key_count == KEYS) return;
    unsigned at = (key_head + key_count++) % KEYS;
    keys[at].code = code;
    if (code == KEY_TAP) {
        keys[at].col = press_x / CELL_W;
        keys[at].row = press_y / CELL_H;
    }
}

/* A key's character on the US layout, or its KEY_ code, or 0. */
static int key_code(const struct user_input_event *event) {
    unsigned code = event->code;
    bool shift = event->modifiers & INPUT_SHIFT;
    if (event->modifiers & (INPUT_ALT | INPUT_META)) return 0;
    int c = 0;
    if (code >= 16 && code <= 25) c = "qwertyuiop"[code - 16];
    else if (code >= 30 && code <= 38) c = "asdfghjkl"[code - 30];
    else if (code >= 44 && code <= 50) c = "zxcvbnm"[code - 44];
    if (c) {
        if (event->modifiers & INPUT_CTRL) return c - 'a' + 1;
        return shift != !!(event->modifiers & INPUT_CAPS_LOCK) ? c - 'a' + 'A' : c;
    }
    if (event->modifiers & INPUT_CTRL) return 0;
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
        {1, KEY_ESC, KEY_ESC},
        {103, KEY_UP, KEY_UP},
        {108, KEY_DOWN, KEY_DOWN},
        {105, KEY_LEFT, KEY_LEFT},
        {106, KEY_RIGHT, KEY_RIGHT},
        {102, KEY_HOME, KEY_HOME},
        {107, KEY_END, KEY_END},
        {104, KEY_PGUP, KEY_PGUP},
        {109, KEY_PGDN, KEY_PGDN},
        {111, KEY_DELETE, KEY_DELETE},
    };
    for (unsigned i = 0; i < sizeof(others) / sizeof(*others); ++i)
        if (code == others[i].code) return shift ? others[i].shifted : others[i].plain;
    return 0;
}

static void pointer(const struct user_input_event *event) {
    mouse_x = event->x;
    mouse_y = event->y + view_row * CELL_H;
    if (event->flags & INPUT_CANCEL) {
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
    if (!finger) return;
    if (abs(event->x - press_x) > TAP_SLACK || abs(event->y - press_y) > TAP_SLACK) moved = true;
    if (gestures && moved)
        /* The text follows the finger: a row up is a row further down the text. */
        for (; abs(event->y - drag_y) >= CELL_H; drag_y += event->y < drag_y ? -CELL_H : CELL_H)
            key(event->y < drag_y ? KEY_SCROLL_DOWN : KEY_SCROLL_UP);
    if (event->code == 2) {
        buttons = 0;
        finger = false;
        if (!moved) {
            /* The keyboard comes back after the tap, which is for the rows
             * as they were laid out under the finger. */
            keyboard_refused = false;
            if (gestures) key(KEY_TAP);
        }
    }
}

static void handle(const struct user_input_event *event) {
    if (event->type == INPUT_POINTER) pointer(event);
    else if (event->type == INPUT_KEY && (event->flags & INPUT_DOWN)) {
        int code = key_code(event);
        if (code == KEY_CTRL_C && running) term_stop = 1;
        else if (code) key(code);
    } else if (event->type == INPUT_WHEEL) {
        if (gestures && event->delta_y) key(event->delta_y < 0 ? KEY_SCROLL_DOWN : KEY_SCROLL_UP);
    } else if (event->type == INPUT_VIEWPORT || event->type == INPUT_FOCUS ||
               event->type == INPUT_RESET) {
        /* Each carries the surface's height in view. */
        if (event->type != INPUT_VIEWPORT) {
            buttons = 0;
            finger = false;
        }
        int height = event->y > HEIGHT ? HEIGHT : event->y;
        if (height <= 0) return;
        if (height != viewport) {
            viewport = height;
            if (gestures) key(KEY_RESIZE);
        }
        /* The keyboard's coming and going shows in the height alone. */
        if (height < HEIGHT) keyboard_refused = false;
        else if (event->type == INPUT_VIEWPORT && keyboard_on) keyboard_refused = true;
        keyboard_on = height < HEIGHT;
    }
}

/* Read the waiting input, drop the touch keyboard nobody has wanted for a
 * while and show what changed. */
static void pump(void) {
    struct user_input_event event;
    while (sos2_next_event(&event) == 1) handle(&event);
    pumped_at = now_us();
    if (keyboard_on && pumped_at - keys_wanted_at > KEYBOARD_US) {
        (void)sos2_input_method(0);
        keyboard_on = false;
    }
    show();
}

static void want_keys(void) {
    if (keyboard_unwanted) return;
    keys_wanted_at = now_us();
    if (!keyboard_on && !keyboard_refused) {
        (void)sos2_input_method(1);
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

int term_keyboard(void) {
    want_keys();
    term_poll();
    if (!key_count) return -1;
    int code = keys[key_head].code;
    if (code == KEY_TAP) {
        tap_col = keys[key_head].col;
        tap_row = keys[key_head].row;
    }
    key_head = (key_head + 1) % KEYS;
    --key_count;
    return code;
}

int term_getchar(void) {
    for (;;) {
        want_keys();
        pump();
        if (key_count) return term_keyboard();
        if (term_stop) return KEY_CTRL_C;
        nap(10000);
    }
}

int term_mouse(int *x, int *y) {
    term_poll();
    *x = mouse_x;
    *y = mouse_y;
    return buttons;
}

void term_gestures(int enabled) {
    gestures = enabled;
    finger = false;
}

void term_tap(int *at_col, int *at_row) {
    *at_col = tap_col;
    *at_row = tap_row;
}

void term_console(int *width_cells, int *height_cells) {
    *width_cells = cols;
    *height_cells = ROWS;
}

void term_color(uint8_t new_fg, uint8_t new_bg) {
    fg = new_fg & 15;
    bg = new_bg & 15;
}

void term_cursor(int to_col, int to_row) {
    cursor_visible = to_col >= 0 && to_row >= 0;
    if (!cursor_visible) return;
    col = to_col < cols ? to_col : cols - 1;
    row = line_start = to_row < ROWS ? to_row : ROWS - 1;
}

void term_clear(int at_row) {
    if (at_row >= ROWS) return;
    if (at_row >= 0) {
        clear_row(at_row);
        if (line_start < at_row && at_row <= row) line_start = at_row;
        return;
    }
    fill(0, 0, width, HEIGHT, palette[bg]);
    col = row = line_start = 0;
}

void term_putchar(char c) { emit(c); }

void term_print(const char *s) {
    while (*s) emit(*s++);
}

/* Positioned output leaves the cursor where it was. */
void term_putchar_at(char c, int at_col, int at_row) {
    if (at_col >= 0 && at_col < cols && at_row >= 0 && at_row < ROWS) put(c, at_col, at_row);
}

void term_print_at(const char *s, int at_col, int at_row) {
    if (at_col < 0) return;
    for (; *s && at_col < cols; ++s, ++at_col) term_putchar_at(*s, at_col, at_row);
}

void term_display(int *width_pixels, int *height_pixels) {
    *width_pixels = width;
    *height_pixels = HEIGHT;
}

void term_fill(int x, int y, int w, int h, uint32_t rgb) { fill(x, y, w, h, rgb & 0xffffff); }

void term_sleep(int ms) {
    if (ms <= 0) return;
    uint64_t end = now_us() + (uint64_t)ms * 1000;
    for (;;) {
        pump();
        uint64_t now = now_us();
        if (now >= end || term_stop) return;
        nap(end - now < 10000 ? end - now : 10000);
    }
}

uint32_t term_ticks(void) { return (uint32_t)(now_us() / 1000); }

int term_file_info(const char *path, int *size) {
    struct stat info;
    if (stat(path, &info) || (!S_ISREG(info.st_mode) && !S_ISDIR(info.st_mode))) return -1;
    if (size) *size = info.st_size > INT32_MAX ? INT32_MAX : (int)info.st_size;
    return S_ISDIR(info.st_mode) ? FILE_TYPE_DIR : FILE_TYPE_FILE;
}

int term_file_read(const char *path, char *buf, int len) {
    int fd = open(path, O_RDONLY), done = 0;
    if (fd < 0) return -1;
    while (done < len) {
        ssize_t n = read(fd, buf + done, (size_t)(len - done));
        if (n < 0) done = -1;
        if (n <= 0) break;
        done += (int)n;
    }
    close(fd);
    return done;
}

int term_file_write(const char *path, const char *buf, int len) {
    char target[FILE_PATH_MAX + 1];
    if (len < 0) {
        errno = EINVAL;
        return -1;
    }
    if (sos2_absolute_path(path, target)) return -1;
    /* Stage on the destination volume. Even a short write or a failed
     * littlefs close must leave the previously saved file intact. */
    char temporary[sizeof("/data/.save-XXXXXX")];
    if (!strncmp(target, "/data/", 6)) strcpy(temporary, "/data/.save-XXXXXX");
    else if (!strncmp(target, "/tmp/", 5)) strcpy(temporary, "/tmp/.save-XXXXXX");
    else {
        errno = !strcmp(target, "/data") || !strcmp(target, "/tmp") ? EISDIR : EROFS;
        return -1;
    }
    int fd = mkstemp(temporary), done = 0, error = 0;
    if (fd < 0) return -1;
    while (done < len) {
        ssize_t n = write(fd, buf + done, (size_t)(len - done));
        if (n <= 0) {
            error = n < 0 ? errno : EIO;
            break;
        }
        done += (int)n;
    }
    if (close(fd) && !error) error = errno;
    if (!error) {
        if (!rename(temporary, target)) return done;
        error = errno;
    }
    unlink(temporary);
    errno = error;
    return -1;
}

int term_file_delete(const char *path) { return unlink(path) ? -1 : 0; }

int term_file_cwd(char *buf, int len) { return getcwd(buf, (size_t)len) ? 0 : -1; }

static int by_name(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

int term_file_list(const char *path, void (*each)(const char *name)) {
    DIR *directory = opendir(path);
    if (!directory) return -1;
    char **names = 0;
    size_t count = 0, room = 0;
    int result = 0;
    for (struct dirent *entry; !result && (entry = readdir(directory));) {
        if (entry->d_type != DT_REG) continue;
        if (count == room) {
            char **more = realloc(names, (room = room ? room * 2 : 32) * sizeof(*names));
            if (!more) result = -1;
            else names = more;
        }
        if (!result && !(names[count] = strdup(entry->d_name))) result = -1;
        if (!result) ++count;
    }
    closedir(directory);
    if (count) qsort(names, count, sizeof(*names), by_name);
    for (size_t i = 0; i < count; ++i) {
        if (!result) each(names[i]);
        free(names[i]);
    }
    free(names);
    return result;
}

/* A socket is a place for one connection, which connect makes: SOS2's calls
 * need no socket before it. */
enum { SOCKETS = 2 };
static struct {
    bool used;
    int handle;
} sockets[SOCKETS];

static bool socket_valid(int sd) { return sd >= 0 && sd < SOCKETS && sockets[sd].used; }

int term_net_socket(void) {
    for (int sd = 0; sd < SOCKETS; ++sd)
        if (!sockets[sd].used) {
            sockets[sd].used = true;
            sockets[sd].handle = -1;
            return sd;
        }
    return -1;
}

int term_net_connect(int sd, const char *host_port) {
    if (!socket_valid(sd)) return -1;
    if (sockets[sd].handle < 0) {
        /* "host:port", the port 1 to 65535 in digits alone. */
        char host[USER_NET_HOST_MAX + 1];
        const char *colon = strrchr(host_port, ':');
        size_t length = colon ? (size_t)(colon - host_port) : 0;
        if (!length || length > USER_NET_HOST_MAX) return -1;
        unsigned port = 0;
        for (const char *digit = colon + 1; *digit; ++digit) {
            if (*digit < '0' || *digit > '9' || (port = port * 10 + (unsigned)(*digit - '0')) > 65535)
                return -1;
        }
        if (!port) return -1;
        memcpy(host, host_port, length);
        host[length] = 0;
        if ((sockets[sd].handle = sos2_net_connect(host, port)) < 0) return -1;
    }
    struct user_net_status status;
    if (sos2_net_status(sockets[sd].handle, &status) || status.state == NET_FAILED) return -1;
    return status.state == NET_CONNECTED ? 0 : NET_PENDING;
}

int term_net_send(int sd, const void *buf, int len) {
    if (!socket_valid(sd) || sockets[sd].handle < 0 || len < 0) return -1;
    int n = sos2_net_send(sockets[sd].handle, buf,
                          (size_t)len > USER_NET_IO_MAX ? USER_NET_IO_MAX : (size_t)len);
    return n >= 0 ? n : errno == EAGAIN ? 0 : -1;
}

int term_net_recv(int sd, void *buf, int len) {
    if (!socket_valid(sd) || sockets[sd].handle < 0 || len <= 0) return -1;
    int n = sos2_net_recv(sockets[sd].handle, buf,
                          (size_t)len > USER_NET_IO_MAX ? USER_NET_IO_MAX : (size_t)len);
    /* No bytes read is the peer's close; none waiting is EAGAIN. */
    return n > 0 ? n : n < 0 && errno == EAGAIN ? 0 : -1;
}

int term_net_close(int sd) {
    if (!socket_valid(sd)) return -1;
    if (sockets[sd].handle >= 0) (void)sos2_net_close(sockets[sd].handle);
    sockets[sd].used = false;
    return 0;
}

void term_start(void) {
    width = (int)sos2_surface_width();
    cols = width / CELL_W;
    screen = (struct framebuffer){.pixels = canvas,
                                  .width = (uint32_t)width,
                                  .height = HEIGHT,
                                  .stride = (uint32_t)width * 4,
                                  .format = PIXEL_ARGB8888};
    redraw = true;
    term_clear(-1);
}
