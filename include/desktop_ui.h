#ifndef SOS2_DESKTOP_UI_H
#define SOS2_DESKTOP_UI_H
#include "gfx.h"

/* Shared by the desktop, Wi-Fi, Remote and Update. A wide button spans two
 * ordinary buttons and their gap. Groups are a full space apart.
 * Text starts at the margin or one inset inside a field or card. */
enum {
    DESKTOP_MARGIN = 16,
    DESKTOP_INSET = 8,
    DESKTOP_GAP = 6,
    DESKTOP_SPACE = 12,
    CONTROL_HEIGHT = 36,
    BUTTON_WIDTH = 104,
    BUTTON_PITCH = BUTTON_WIDTH + DESKTOP_GAP,
    WIDE_BUTTON = BUTTON_PITCH + BUTTON_WIDTH
};

enum {
    DESKTOP_BACKGROUND = 0x17232c,
    DESKTOP_PANEL = 0x0f181d,
    DESKTOP_TEXT = 0xf1f5f6,
    DESKTOP_MUTED = 0xb9c9d0,
    DESKTOP_BUTTON = 0x31515c,
    DESKTOP_DISABLED = 0x22363f,
    DESKTOP_ACCENT = 0x61e0bd,
    DESKTOP_WARNING = 0xef7766
};

static inline void desktop_button(struct framebuffer *screen, int x, int y, int width,
                                  const char *label, uint32_t fill, uint32_t ink) {
    gfx_rect(screen, x, y, width, CONTROL_HEIGHT, fill);
    gfx_text(screen, x + (width - gfx_text_width(label, 2)) / 2,
             y + (CONTROL_HEIGHT - 16) / 2, label, 2, ink);
}
#endif
