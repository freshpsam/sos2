#include "widgets.h"
#include "keyboard.h"
#include "page_host.h"
#include "platform.h"
#include "sos2/us_keys.h"

void widget_button(struct framebuffer *screen, unsigned x, unsigned y, unsigned width,
                   const char *text, bool marked) {
    desktop_button(screen, x, y, width, text, DESKTOP_BUTTON, DESKTOP_TEXT);
    if (marked)
        gfx_rect(screen, x + (width - 48) / 2, y + CONTROL_HEIGHT - 4, 48, 3, DESKTOP_ACCENT);
}

struct widget_column widget_grid_column(unsigned column, unsigned columns, unsigned gap) {
    unsigned span = page_host_surface_width() - 2 * WIDGET_GRID_LEFT + gap;
    unsigned start = column * span / columns, end = (column + 1) * span / columns;
    return (struct widget_column){WIDGET_GRID_LEFT + start, end - start - gap};
}

struct widget_column widget_card_column(unsigned column) {
    return widget_grid_column(column, WIDGET_CARD_COLUMNS, DESKTOP_GAP);
}

int widget_card_at(unsigned x, unsigned y, unsigned top) {
    if (y < top || (y - top) % WIDGET_CARD_PITCH >= WIDGET_CARD_HEIGHT) return -1;
    for (unsigned i = 0; i < WIDGET_CARD_COLUMNS; ++i) {
        struct widget_column card = widget_card_column(i);
        if (x >= card.x && x < card.x + card.width)
            return (int)((y - top) / WIDGET_CARD_PITCH * WIDGET_CARD_COLUMNS + i);
    }
    return -1;
}

void widget_card(struct framebuffer *screen, unsigned x, unsigned y, unsigned width,
                 const char *title, const char *detail, bool dim) {
    gfx_rect(screen, x, y, width, WIDGET_CARD_HEIGHT, dim ? DESKTOP_DISABLED : DESKTOP_BUTTON);
    unsigned room = width - 2 * DESKTOP_INSET;
    gfx_text_within(screen, x + DESKTOP_INSET, y + WIDGET_CARD_TITLE, title, DESKTOP_SCALE,
                    dim ? DESKTOP_MUTED : DESKTOP_TEXT, room);
    gfx_text_within(screen, x + DESKTOP_INSET, y + WIDGET_CARD_DETAIL, detail, 1, DESKTOP_MUTED,
                    room);
}

static unsigned arrow_x(bool next) {
    return next ? page_host_surface_width() - DESKTOP_MARGIN - WIDGET_ARROW_WIDTH : DESKTOP_MARGIN;
}

int widget_arrow_at(unsigned x) {
    if (x >= arrow_x(false) && x < arrow_x(false) + WIDGET_ARROW_WIDTH) return -1;
    if (x >= arrow_x(true) && x < arrow_x(true) + WIDGET_ARROW_WIDTH) return 1;
    return 0;
}

void widget_arrows(struct framebuffer *s, unsigned top, unsigned height, bool previous, bool next) {
    for (unsigned i = 0; i < 2; ++i) {
        unsigned x = arrow_x(i != 0);
        bool enabled = i ? next : previous;
        const char *label = i ? ">" : "<";
        gfx_rect(s, x, top, WIDGET_ARROW_WIDTH, height,
                 enabled ? DESKTOP_BUTTON : DESKTOP_DISABLED);
        desktop_label(s, x, top, WIDGET_ARROW_WIDTH, height, label, 3,
                      enabled ? DESKTOP_TEXT : DESKTOP_MUTED);
    }
}

struct pager widget_pager(unsigned *page, unsigned size, unsigned count) {
    unsigned last = count ? (count - 1) / size : 0;
    if (*page > last) *page = last;
    unsigned first = *page * size;
    return (struct pager){first, *page < last ? size : count - first, *page != 0, *page < last};
}

void widget_field_clear(struct text_field *f) {
    wipe(f->text, f->capacity);
    f->length = f->cursor = f->offset = 0;
    f->all = false;
}

/* text at the cursor, in place of a selection. */
static void field_insert(struct text_field *f, const char *text, unsigned length) {
    if (f->all) widget_field_clear(f);
    memmove(f->text + f->cursor + length, f->text + f->cursor, f->length - f->cursor + 1);
    memcpy(f->text + f->cursor, text, length);
    f->cursor += length;
    f->length += length;
}

/* The clipboard's first line into the field, or why it is left as it is. */
static const char *field_paste(struct text_field *f) {
    size_t length;
    const char *text = page_host_clipboard(&length);
    unsigned n = 0, kept = f->all ? 0 : f->length;
    for (; n < length && text[n] != '\r' && text[n] != '\n'; ++n) {
        if (n + kept + 1 >= f->capacity) return "Pasted text is too long";
        if ((unsigned char)text[n] < 32 || (unsigned char)text[n] > 126)
            return "Paste requires printable ASCII";
    }
    if (n) field_insert(f, text, n);
    return 0;
}

enum field_change widget_field_key(struct text_field *f, const struct user_event *event, char text,
                                   const char **error) {
    enum { BACKSPACE = 14, A = 30, HOME = 102, LEFT = 105, RIGHT, END, DELETE = 111 };

    unsigned code = event->code;
    if (key_paste(event)) {
        *error = field_paste(f);
        return FIELD_EDITED;
    }
    if (code == A && (event->modifiers & USER_KEY_CTRL)) {
        f->all = true;
        return FIELD_MOVED;
    }
    if (code == HOME || code == LEFT || code == RIGHT || code == END) {
        if (code == HOME) f->cursor = 0;
        else if (code == END) f->cursor = f->length;
        else if (code == LEFT && f->cursor) --f->cursor;
        else if (code == RIGHT && f->cursor < f->length) ++f->cursor;
        f->all = false;
        return FIELD_MOVED;
    }
    if (code == BACKSPACE || code == DELETE) {
        if (f->all) widget_field_clear(f);
        else if (code == DELETE ? f->cursor < f->length : f->cursor > 0) {
            if (code == BACKSPACE) --f->cursor;
            memmove(f->text + f->cursor, f->text + f->cursor + 1, f->length - f->cursor);
            --f->length;
        }
        return FIELD_EDITED;
    }
    if (!text && !(event->modifiers & (USER_KEY_CTRL | USER_KEY_ALT | USER_KEY_META)))
        text = us_key_text(code, event->modifiers);
    if (text < 32 || text > 126) return FIELD_SAME;
    if (!f->all && f->length + 1 >= f->capacity) return FIELD_FULL;
    field_insert(f, &text, 1);
    return FIELD_EDITED;
}

/* The field stays light, as the rest of the desktop's light text is, edited
 * or not: a selection is a pale highlight behind the text, never behind an
 * empty field, and the dark text stays dark on it. */
void widget_field_render(struct framebuffer *screen, struct text_field *f, unsigned x, unsigned y,
                         unsigned width, bool editing, bool hidden) {
    unsigned room = (width - 2 * DESKTOP_INSET) / DESKTOP_ADVANCE;
    if (f->cursor < f->offset) f->offset = f->cursor;
    if (f->cursor > f->offset + room - 1) f->offset = f->cursor - (room - 1);
    char line[USER_SURFACE_WIDTH_MAX / DESKTOP_ADVANCE + 1] = {0};
    for (unsigned i = 0; i < room && f->offset + i < f->length; ++i)
        line[i] = hidden ? '*' : f->text[f->offset + i];
    int left = (int)x + DESKTOP_INSET, top = (int)y + (CONTROL_HEIGHT - DESKTOP_TEXT_HEIGHT) / 2;
    int mark = (int)y + DESKTOP_GAP, height = CONTROL_HEIGHT - 2 * DESKTOP_GAP;
    int shown = gfx_text_width(line, DESKTOP_SCALE);
    bool selected = editing && f->all && shown;
    gfx_rect(screen, (int)x, (int)y, (int)width, CONTROL_HEIGHT, DESKTOP_TEXT);
    if (selected) gfx_rect(screen, left - 2, mark, shown + 4, height, 0xb7eddf);
    gfx_text(screen, left, top, line, DESKTOP_SCALE, DESKTOP_BACKGROUND);
    if (editing && !selected)
        gfx_rect(screen, left + (int)(f->cursor - f->offset) * DESKTOP_ADVANCE, mark, 2, height,
                 DESKTOP_BACKGROUND);
    wipe(line, sizeof(line));
}
