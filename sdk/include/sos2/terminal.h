/* The terminal draws character cells into a program's page surface and
 * provides keyboard, pointer, file and socket access. Rabbit (apps/rabbit)
 * and Filer (programs/filer) use it. */
#ifndef SOS2_TERMINAL_H
#define SOS2_TERMINAL_H
#include <stdint.h>

/* What term_getchar and term_keyboard return besides ASCII. */
enum {
    KEY_CTRL_C = 0x03,
    KEY_CTRL_D = 0x04,
    KEY_BACKSPACE = 0x08,
    KEY_ENTER = 0x0A,
    KEY_CTRL_Q = 0x11,
    KEY_CTRL_S = 0x13,
    KEY_ESC = 0x1B,
    KEY_UP = 0x80,
    KEY_DOWN,
    KEY_LEFT,
    KEY_RIGHT,
    KEY_HOME,
    KEY_END,
    KEY_PGUP,
    KEY_PGDN,
    KEY_DELETE,
    /* Only with term_gestures(1), for a program that lays itself out in the
     * rows in view: a tap, at term_tap's cell; a finger's drag or a wheel's
     * turn, one code for each row; and a change of the rows in view. */
    KEY_TAP = 0x90,
    KEY_SCROLL_UP,
    KEY_SCROLL_DOWN,
    KEY_RESIZE,
};

/* The 16 console colors, as color() numbers them. */
enum { COLOR_BLACK = 0, COLOR_LIGHT_GREY = 7, COLOR_DARK_GREY = 8, COLOR_WHITE = 15 };

/* Before any other call: the console, cleared. */
void term_start(void);

/* Keys. term_getchar waits for one and term_keyboard returns the next one or
 * -1, both with the touch keyboard up unless term_touch_keyboard(0) said that
 * the program has nothing to type just now. */
int term_getchar(void);
int term_keyboard(void);
void term_touch_keyboard(int wanted);
/* The pointer or finger: the button mask (left 1, right 2, middle 4; a finger
 * is the left button) and its position in display pixels. */
int term_mouse(int *x, int *y);
void term_gestures(int enabled);
void term_tap(int *col, int *row);

/* The console, in character cells. Every cell is on the surface, but the
 * touch keyboard covers the lower ones: the surface then shows the
 * term_visible_rows() rows that hold the cursor, or with term_gestures(1)
 * the first ones. */
void term_console(int *cols, int *rows);
int term_visible_rows(void);
void term_color(uint8_t fg, uint8_t bg);
void term_cursor(int col, int row); /* a negative position hides the cursor */
void term_clear(int row);           /* a negative row clears the whole console */
void term_putchar(char c);
void term_putchar_at(char c, int col, int row);
void term_print(const char *s);
void term_print_at(const char *s, int col, int row);

/* The display under the cells, in pixels and 0x00RRGGBB colors. */
void term_display(int *width, int *height);
void term_fill(int x, int y, int w, int h, uint32_t rgb);

void term_sleep(int ms);
uint32_t term_ticks(void); /* milliseconds since boot */

/* A running program: between term_run(1) and term_run(0) Ctrl-C is no key but
 * sets term_stop, which ends the waits above early (term_getchar returns
 * KEY_CTRL_C). term_poll, for the interpreter to call as it works, shows what
 * was printed and reads the waiting input when a frame's time has passed. */
extern int term_stop;
void term_run(int running);
void term_poll(void);

/* Files. */
enum { FILE_TYPE_FILE = 0, FILE_TYPE_DIR = 1, FILE_PATH_MAX = 127 };
int term_file_info(const char *path, int *size); /* FILE_TYPE_*, or -1; the size is optional */
int term_file_read(const char *path, char *buf, int len);
int term_file_write(const char *path, const char *buf, int len); /* create or replace */
int term_file_delete(const char *path);
int term_file_cwd(char *buf, int len);
/* Call each with the names of the files in a directory, in order. */
int term_file_list(const char *path, void (*each)(const char *name));

/* TCP sockets, two at most. Calls return -1 on error. */
enum { NET_PENDING = -2 };
int term_net_socket(void);                           /* descriptor */
int term_net_connect(int sd, const char *host_port); /* "host:port": 0 or NET_PENDING */
int term_net_send(int sd, const void *buf, int len); /* bytes sent, or 0 if busy */
int term_net_recv(int sd, void *buf, int len);       /* bytes read, or 0 if none */
int term_net_close(int sd);

#endif
