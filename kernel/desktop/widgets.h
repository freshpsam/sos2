#ifndef SOS2_WIDGETS_H
#define SOS2_WIDGETS_H
#include "graphics.h"
#include "sos2/desktop_ui.h"
#include "user_abi.h"

/* What the desktop's own screens are made of (widgets.c), in the desktop's
 * coordinates. */

/* A button CONTROL_HEIGHT tall, its label centred at the labels' size; marked
 * (chosen, or its program running), a green bar under the label, as under a
 * running app in the dock. */
void widget_button(struct framebuffer *, unsigned x, unsigned y, unsigned width, const char *text,
                   bool marked);
/* Whether x is on a button BUTTON_WIDTH wide at left. */
static inline bool in_button(unsigned x, unsigned left) {
    return x >= left && x < left + BUTTON_WIDTH;
}

/* Browser pages and nearby networks share two columns between the arrows.
 * Each card shows a title over a detail in smaller type. */
enum {
    WIDGET_CARD_COLUMNS = 2,
    WIDGET_CARD_HEIGHT = 56,
    WIDGET_CARD_TITLE = (WIDGET_CARD_HEIGHT - DESKTOP_PAIR_HEIGHT) / 2,
    WIDGET_CARD_DETAIL = WIDGET_CARD_TITLE + DESKTOP_DETAIL_OFFSET,
    WIDGET_CARD_PITCH = WIDGET_CARD_HEIGHT + DESKTOP_GAP,
    WIDGET_ARROW_WIDTH = CONTROL_HEIGHT,
    WIDGET_GRID_LEFT = DESKTOP_MARGIN + WIDGET_ARROW_WIDTH + DESKTOP_GAP
};
#define WIDGET_GRID_HEIGHT(rows) ((rows) * WIDGET_CARD_PITCH - DESKTOP_GAP)
struct widget_column {
    unsigned x, width;
};
/* Divide the space between arrows at column boundaries. Rounding affects
 * the widths by at most one pixel and leaves the gaps unchanged. */
struct widget_column widget_grid_column(unsigned column, unsigned columns, unsigned gap);
struct widget_column widget_card_column(unsigned column);
/* Row-major index in a grid starting at top, or -1 in a gap. */
int widget_card_at(unsigned x, unsigned y, unsigned top);
void widget_card(struct framebuffer *, unsigned x, unsigned y, unsigned width, const char *title,
                 const char *detail, bool dim);
/* The arrows span the grid or dock. Once y is inside it, x selects a side. */
void widget_arrows(struct framebuffer *, unsigned top, unsigned height, bool previous, bool next);
int widget_arrow_at(unsigned x); /* -1, +1 or 0 */
/* The part of a list of count entries, size at a time, that its page shows:
 * the last one's once entries went and page is past it. */
struct pager {
    unsigned first, count; /* entries on this page */
    bool back, next;
};
struct pager widget_pager(unsigned *page, unsigned size, unsigned count);

/* A one-line text field (the address, the Wi-Fi password): text in capacity
 * bytes with its terminator, all of it selected or not, shown from offset on. */
struct text_field {
    char *text;
    unsigned capacity, length, cursor, offset;
    bool all;
};
enum field_change { FIELD_SAME, FIELD_MOVED, FIELD_EDITED, FIELD_FULL };
/* A key's press in a field, text its character if the caller knows it. A paste
 * that cannot be leaves the field as it is and sets error. */
enum field_change widget_field_key(struct text_field *, const struct user_event *, char text,
                                   const char **error);
void widget_field_clear(struct text_field *);
/* CONTROL_HEIGHT tall, scrolled to keep the cursor in view, which shows, as a
 * selection does, only while edited; hidden, each character is a *. */
void widget_field_render(struct framebuffer *, struct text_field *, unsigned x, unsigned y,
                         unsigned width, bool editing, bool hidden);
#endif
