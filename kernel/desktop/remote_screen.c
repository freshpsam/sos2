#include "panels.h"
#include "display.h"
#include "remote/file_server.h"
#include "net/network.h"
#include "page_host.h"
#include "platform.h"
#include "widgets.h"
#include "remote/desktop.h"
#include "remote/telnet.h"

/* All three services share the network address. Read each lwIP address
 * before asking for another. */
enum service { VNC, FTP, TELNET, SERVICES };
enum {
    HEADER_Y = SURFACE_TOP + DESKTOP_GAP,
    INFO_Y = HEADER_Y + CONTROL_HEIGHT + DESKTOP_SPACE,
    LABEL_Y = INFO_Y + WIDGET_CARD_HEIGHT + DESKTOP_SPACE,
    TABLE_Y = LABEL_Y + DESKTOP_SMALL_HEIGHT + DESKTOP_GAP,
    ROW_HEIGHT = 72,
    ROW_PITCH = ROW_HEIGHT + DESKTOP_GAP,
    NOTE_Y = TABLE_Y + SERVICES * ROW_PITCH - DESKTOP_GAP + DESKTOP_SPACE
};

static const char *peer(enum service service, unsigned slot) {
    if (service == FTP) return file_server_peer(slot);
    return service == VNC ? remote_desktop_peer() : telnet_peer();
}

static unsigned size_left(void) {
    return page_host_surface_width() - DESKTOP_MARGIN - WIDE_BUTTON;
}

enum remote_size desktop_remote_hit(unsigned x, unsigned y) {
    if (y < HEADER_Y || y >= HEADER_Y + CONTROL_HEIGHT || x < size_left()) return REMOTE_NONE;
    x -= size_left();
    if (x < BUTTON_WIDTH) return REMOTE_DEFAULT;
    return x >= BUTTON_PITCH && x < WIDE_BUTTON ? REMOTE_VIDEO : REMOTE_NONE;
}

static void size_button(struct framebuffer *s, unsigned x, unsigned rows, bool enabled) {
    char label[12];
    strcpy(decimal(label, rows), "p");
    bool active = s->height == rows;
    if (enabled)
        widget_button(s, x, HEADER_Y, BUTTON_WIDTH, label, active);
    else
        desktop_button(s, x, HEADER_Y, BUTTON_WIDTH, label, DESKTOP_DISABLED,
                       active ? DESKTOP_ACCENT : DESKTOP_MUTED);
}

void desktop_remote_render(struct framebuffer *s, unsigned default_rows, bool ready_to_switch) {
    unsigned width = page_host_surface_width() - 2 * DESKTOP_MARGIN;
    const char *address = network_address();
    bool available = remote_desktop_available(), ready = available && address;
    const char *status = !available ? "Remote access unavailable"
                         : !address ? "Waiting for a network address"
                                    : "All services on";
    if (default_rows > SCREEN_HEIGHT) {
        unsigned x = size_left();
        size_button(s, x, default_rows, ready_to_switch);
        size_button(s, x + BUTTON_PITCH, SCREEN_HEIGHT, ready_to_switch);
        if (ready)
            status = ready_to_switch ? "Changing desktop size disconnects VNC"
                                     : "Close pages, apps and Shell to change size";
    }
    gfx_text(s, DESKTOP_MARGIN, HEADER_Y + DESKTOP_TITLE_OFFSET, "REMOTE", DESKTOP_SCALE,
             DESKTOP_TEXT);
    gfx_text(s, DESKTOP_MARGIN, HEADER_Y + DESKTOP_STATUS_OFFSET, status, 1,
             ready ? DESKTOP_ACCENT : DESKTOP_MUTED);
    desktop_info(s, DESKTOP_MARGIN, INFO_Y, width, WIDGET_CARD_HEIGHT, "IP ADDRESS",
                 address ? address : "Offline", NULL);

    unsigned left = DESKTOP_MARGIN + DESKTOP_INSET, port = left + width / 3,
             clients = left + 2 * width / 3;
    gfx_text(s, left, LABEL_Y, "SERVICE", 1, DESKTOP_MUTED);
    gfx_text(s, port, LABEL_Y, "TCP PORT", 1, DESKTOP_MUTED);
    gfx_text(s, clients, LABEL_Y, "CONNECTED CLIENTS", 1, DESKTOP_MUTED);
    static const struct {
        const char *name, *detail;
        unsigned port;
    } services[SERVICES] = {[VNC] = {"VNC", "Desktop", REMOTE_DESKTOP_PORT},
                            [FTP] = {"FTP", "Files", FILE_SERVER_PORT},
                            [TELNET] = {"TELNET", "Shell", TELNET_PORT}};
    for (unsigned i = 0; i < SERVICES; ++i) {
        unsigned y = TABLE_Y + i * ROW_PITCH;
        char text[32];
        gfx_rect(s, DESKTOP_MARGIN, y, width, ROW_HEIGHT, DESKTOP_PANEL);
        unsigned title = y + (ROW_HEIGHT - DESKTOP_PAIR_HEIGHT) / 2;
        unsigned detail = title + DESKTOP_DETAIL_OFFSET;
        gfx_text(s, left, title, services[i].name, DESKTOP_SCALE, DESKTOP_TEXT);
        gfx_text(s, left, detail, services[i].detail, 1, DESKTOP_MUTED);
        decimal(text, services[i].port);
        gfx_text(s, port, title, text, DESKTOP_SCALE, DESKTOP_TEXT);
        if (i == FTP) {
            char *end = decimal(stpcpy(text, "Passive "), FILE_SERVER_DATA_PORT);
            decimal(stpcpy(end, "-"), FILE_SERVER_DATA_PORT + FILE_SERVER_SESSIONS - 1);
            gfx_text(s, port, detail, text, 1, DESKTOP_MUTED);
        }
        unsigned first = title + (DESKTOP_TEXT_HEIGHT - DESKTOP_SMALL_HEIGHT) / 2;
        unsigned n = 0, slots = i == FTP ? FILE_SERVER_SESSIONS : 1;
        for (unsigned j = 0; ready && j < slots; ++j) {
            const char *ip = peer(i, j);
            if (ip) gfx_text(s, clients, first + DESKTOP_SPACE * n++, ip, 1, DESKTOP_ACCENT);
        }
        if (!n) gfx_text(s, clients, first, ready ? "None" : available ? "Waiting" : "Unavailable",
                         1, DESKTOP_MUTED);
    }
    gfx_text(s, DESKTOP_MARGIN, NOTE_Y,
             "Anyone who can reach this address has full access, unencrypted.", 1,
             DESKTOP_MUTED);
}
