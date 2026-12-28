#include "host.h"
#include "desktop/cursor.h"
#include "desktop/display.h"
#include "desktop/keyboard.h"
#include "desktop/page_host.h"
#include "platform.h"

/* USB keyboards and mice on a phone's or the tablet's screen (host.h),
 * as a PC's are on its monitor (boards/pc/kernel_board.c): the mouse acts as
 * a finger, its button down a touch, and its wheel scrolls; the arrow is the
 * desktop's size (SCREEN_HEIGHT rows) scaled to the panel's. */
static struct framebuffer *screen;
static bool standby;

void usb_desktop_init(struct framebuffer *fb) {
    if (!fb || !gfx_framebuffer_valid(fb)) return;
    screen = fb;
    uint32_t width = gfx_width(fb), height = gfx_height(fb);
    usb_input_screen(width, height, 0, 0, width, height);
    cursor_init(fb, height, SCREEN_HEIGHT);
}

/* Drawn (x, y) as the panel's pixel, which touch events name: a turned
 * panel stores drawn (x, y) in row x at column width - 1 - y. */
static struct pointer_event panel_event(int32_t x, int32_t y, bool down) {
    uint32_t ux = x < 0 ? 0 : (uint32_t)x, uy = y < 0 ? 0 : (uint32_t)y;
    if (!screen->turned) return (struct pointer_event){ux, uy, down, false};
    if (uy >= screen->width) uy = screen->width - 1;
    return (struct pointer_event){screen->width - 1 - uy, ux, down, false};
}

void usb_desktop_poll(void) {
    if (!screen) return;
    struct usb_pointer p;
    for (unsigned budget = 0; budget < 16 && usb_pointer_poll(&p); ++budget) {
        if (standby) continue;
        cursor_show((uint32_t)p.x, (uint32_t)p.y);
        struct pointer_event event = panel_event(p.x, p.y, p.down);
        page_host_input(&event);
        if (p.wheel) page_host_wheel(&event, 0, p.wheel);
    }
    struct user_event key;
    for (unsigned budget = 0; budget < 32 && keyboard_poll(&key); ++budget)
        if (!standby) page_host_keyboard(&key);
    /* The arrow goes with the last pointer. */
    if (!(usb_hid_attached() & USB_HID_POINTER)) cursor_hide();
}

void usb_desktop_standby(bool on) {
    standby = on;
    if (on) cursor_hide();
}
