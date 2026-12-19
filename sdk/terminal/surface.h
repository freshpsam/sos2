#ifndef SOS2_TERMINAL_SURFACE_H
#define SOS2_TERMINAL_SURFACE_H
#include <sos2/graphics.h>

/* For Shell's editor, which draws its touch controls into the terminal
 * and needs the original point of a tap, before rounding to a cell. Both
 * are in the desktop's pixels across, and down in rows of cells CELL_H of
 * them tall (the cells' own pixels rounded to whole ones). */
enum { CELL_H = 18 };
struct framebuffer term_rows(int first, int count);
void term_tap_pixels(int *x, int *y);

/* Keep text for paging at the desktop Shell's input prompts. */
void term_scrollback(void);

/* The prompt editor scrolls with the terminal, unlike a full-screen editor.
 * Move relative to the current row without assuming its absolute position
 * on a remote terminal. */
void term_edit_mode(int enabled);
void term_edit_move(int rows, int column, int erase);
void term_edit_tap(int *column, int *relative_row);
#endif
