/* The terminal library (libterminal.a) provides character cells on a
 * program's surface, keyboard and pointer input. Shell, the Rabbit
 * interpreter and locally built apps can all use it. Files,
 * sockets and time are the C library's and <sos2.h>'s, as for any program. */
#ifndef SOS2_TERMINAL_H
#define SOS2_TERMINAL_H
#include <stdint.h>

/* What term_getchar and term_keyboard return besides ASCII. */
enum {
    TERM_KEY_CTRL_C = 0x03,
    TERM_KEY_CTRL_D = 0x04,
    TERM_KEY_BACKSPACE = 0x08,
    TERM_KEY_ENTER = 0x0A,
    TERM_KEY_CTRL_Q = 0x11,
    TERM_KEY_CTRL_S = 0x13,
    TERM_KEY_ESC = 0x1B,
    TERM_KEY_UP = 0x80,
    TERM_KEY_DOWN,
    TERM_KEY_LEFT,
    TERM_KEY_RIGHT,
    TERM_KEY_HOME,
    TERM_KEY_END,
    TERM_KEY_PGUP,
    TERM_KEY_PGDN,
    TERM_KEY_DELETE,
    /* Only with term_gestures(1), for a program that lays itself out in the
     * rows in view: a tap, at term_tap's cell; a finger's drag or a wheel's
     * turn, one code for each row; and a change of the rows in view. */
    TERM_KEY_TAP = 0x90,
    TERM_KEY_SCROLL_UP,
    TERM_KEY_SCROLL_DOWN,
    TERM_KEY_RESIZE,
    /* With gestures on, the editor reads the whole paste in one operation.
     * Outside the range of bytes received by a text terminal. */
    TERM_KEY_PASTE = 0x100,
};

/* The 16 colors, as term_color numbers them. */
enum {
    TERM_COLOR_BLACK = 0,
    TERM_COLOR_LIGHT_GREY = 7,
    TERM_COLOR_DARK_GREY = 8,
    TERM_COLOR_WHITE = 15,
};

/* Start with a cleared terminal before using term_* directly. Shell-built
 * C apps also start it on their first standard input or output. */
void term_start(void);

/* Keys. term_getchar waits for one and term_keyboard returns the next one or
 * -1, both with the touch keyboard up unless term_touch_keyboard(0) said that
 * the program has nothing to type just now. Paste supplies the first line
 * as printable ASCII, or TERM_KEY_PASTE with term_gestures(1). */
int term_getchar(void);
int term_keyboard(void);
void term_touch_keyboard(int wanted);
/* The pointer or finger: the button mask (left 1, right 2, middle 4; a finger
 * is the left button) and its position in display pixels. */
int term_mouse(int *x, int *y);
void term_gestures(int enabled);
void term_tap(int *col, int *row);

/* The terminal's size in character cells. Every cell is on the surface, but
 * the touch keyboard covers the lower ones: the surface then shows the
 * term_visible_rows() rows that hold the cursor, or with term_gestures(1)
 * the first ones. */
void term_size(int *cols, int *rows);
int term_visible_rows(void);
void term_color(uint8_t fg, uint8_t bg);
void term_cursor(int col, int row); /* a negative position hides the cursor */
void term_clear(int row);           /* a negative row clears every row */
void term_putchar(char c);
void term_putchar_at(char c, int col, int row);
void term_print(const char *s);
void term_print_at(const char *s, int col, int row);

/* The display under the cells, in pixels and 0x00RRGGBB colors. */
void term_display(int *width, int *height);
void term_fill(int x, int y, int w, int h, uint32_t rgb);

/* A running program: between term_run(1) and term_run(0) Ctrl-C is no key but
 * sets term_stop, which ends term_getchar's wait early (it returns
 * TERM_KEY_CTRL_C). term_poll, for the interpreter to call as it works, shows
 * what was printed and reads the waiting input when a frame's time has
 * passed. */
extern int term_stop;
void term_run(int running);
void term_poll(void);
#endif
