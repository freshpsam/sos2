#include "desktop_remote.h"
#include "display.h"
#include "file_server.h"
#include "network.h"
#include "page_host.h"
#include "platform.h"
#include "remote_desktop.h"
#include "telnet.h"

/* All remote services share the address and switch, and none asks for a
 * password. Only this screen presents them. Read each lwIP address before
 * asking for another. */
enum service { VNC, FTP, TELNET, SERVICES };
enum {
    HEADER_Y = SURFACE_TOP + DESKTOP_GAP,
    INFO_Y = HEADER_Y + CONTROL_HEIGHT + DESKTOP_SPACE,
    LABEL_Y = INFO_Y + PAGE_CARD_HEIGHT + DESKTOP_SPACE,
    TABLE_Y = LABEL_Y + DESKTOP_SMALL_HEIGHT + DESKTOP_GAP,
    ROW_HEIGHT = 72,
    ROW_PITCH = ROW_HEIGHT + DESKTOP_GAP,
    NOTE_Y = TABLE_Y + SERVICES * ROW_PITCH - DESKTOP_GAP + DESKTOP_SPACE
};

static bool unavailable;

static unsigned switch_x(void) { return page_host_surface_width() - DESKTOP_MARGIN - WIDE_BUTTON; }

bool desktop_remote_switch_at(unsigned x, unsigned y) {
    return x >= switch_x() && x < switch_x() + WIDE_BUTTON &&
           y >= HEADER_Y && y < HEADER_Y + CONTROL_HEIGHT;
}

void desktop_remote_toggle(void) {
    unavailable = !remote_desktop_set(!remote_desktop_on());
    page_host_remote_changed();
}

static const char *peer(enum service service, unsigned slot) {
    if (service == FTP) return file_server_peer(slot);
    return service == VNC ? remote_desktop_peer() : telnet_peer();
}

void desktop_remote_render(struct framebuffer *s) {
    unsigned width = page_host_surface_width() - 2 * DESKTOP_MARGIN;
    const char *address = network_address();
    bool on = remote_desktop_on(), ready = on && address;
    const char *status = unavailable ? "Remote access unavailable"
                         : !on       ? "All services off"
                         : !address  ? "Waiting for a network address"
                                     : "All services on";
    gfx_text(s, DESKTOP_MARGIN, HEADER_Y + DESKTOP_TITLE_OFFSET, "REMOTE", DESKTOP_SCALE,
             DESKTOP_TEXT);
    gfx_text(s, DESKTOP_MARGIN, HEADER_Y + DESKTOP_STATUS_OFFSET, status, 1,
             ready ? DESKTOP_ACCENT : DESKTOP_MUTED);
    page_host_button(s, switch_x(), HEADER_Y, WIDE_BUTTON, on ? "TURN OFF" : "TURN ON", false);
    desktop_info(s, DESKTOP_MARGIN, INFO_Y, width, PAGE_CARD_HEIGHT, "IP ADDRESS",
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
        if (!n) gfx_text(s, clients, first, ready ? "None" : on ? "Waiting" : "Off",
                         1, DESKTOP_MUTED);
    }
    gfx_text(s, DESKTOP_MARGIN, NOTE_Y,
             "Anyone who can reach this address has full access, unencrypted.", 1,
             DESKTOP_MUTED);
}
