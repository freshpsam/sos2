#include "desktop_remote.h"
#include "display.h"
#include "file_server.h"
#include "network.h"
#include "page_host.h"
#include "platform.h"
#include "remote_desktop.h"
#include "telnet.h"

/* All remote services share the address, password and switch. Only this
 * screen presents them. Read each lwIP address before asking for another. */
enum service { VNC, FTP, TELNET, SERVICES };
enum {
    HEADER_Y = SURFACE_TOP + DESKTOP_GAP,
    INFO_Y = HEADER_Y + CONTROL_HEIGHT + DESKTOP_SPACE,
    LABEL_Y = INFO_Y + PAGE_CARD_HEIGHT + DESKTOP_SPACE,
    TABLE_Y = LABEL_Y + 7 + DESKTOP_GAP,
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

static void info(struct framebuffer *s, unsigned x, unsigned width, const char *label,
                 const char *value) {
    gfx_rect(s, x, INFO_Y, width, PAGE_CARD_HEIGHT, DESKTOP_PANEL);
    gfx_text(s, x + DESKTOP_INSET, INFO_Y + 10, label, 1, DESKTOP_MUTED);
    gfx_text(s, x + DESKTOP_INSET, INFO_Y + 28, value, 2, DESKTOP_TEXT);
}

static const char *peer(enum service service, unsigned slot) {
    if (service == FTP) return file_server_peer(slot);
    return service == VNC ? remote_desktop_peer() : telnet_peer();
}

void desktop_remote_render(struct framebuffer *s) {
    unsigned width = page_host_surface_width() - 2 * DESKTOP_MARGIN;
    unsigned half = (width - DESKTOP_GAP) / 2;
    const char *address = network_address(), *password = remote_desktop_password();
    bool on = remote_desktop_on(), ready = on && address && *password;
    const char *status = unavailable  ? "Remote access unavailable"
                         : !on        ? "All services off"
                         : !address   ? "Waiting for a network address"
                         : !*password ? "Preparing password..."
                                      : "All services on";
    gfx_text(s, DESKTOP_MARGIN, HEADER_Y + 2, "REMOTE", 2, DESKTOP_TEXT);
    gfx_text(s, DESKTOP_MARGIN, HEADER_Y + 24, status, 1,
             ready ? DESKTOP_ACCENT : DESKTOP_MUTED);
    page_host_button(s, switch_x(), HEADER_Y, WIDE_BUTTON, on ? "TURN OFF" : "TURN ON", false);
    info(s, DESKTOP_MARGIN, half, "IP ADDRESS", address ? address : "Offline");
    info(s, DESKTOP_MARGIN + half + DESKTOP_GAP, width - half - DESKTOP_GAP,
         "SHARED PASSWORD", *password ? password : on ? "Waiting..." : "Off");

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
        gfx_text(s, left, y + 16, services[i].name, 2, DESKTOP_TEXT);
        gfx_text(s, left, y + 44, services[i].detail, 1, DESKTOP_MUTED);
        decimal(text, services[i].port);
        gfx_text(s, port, y + 16, text, 2, DESKTOP_TEXT);
        if (i == FTP) {
            char *end = decimal(stpcpy(text, "Passive "), FILE_SERVER_DATA_PORT);
            decimal(stpcpy(end, "-"), FILE_SERVER_DATA_PORT + FILE_SERVER_SESSIONS - 1);
            gfx_text(s, port, y + 44, text, 1, DESKTOP_MUTED);
        }
        unsigned n = 0, slots = i == FTP ? FILE_SERVER_SESSIONS : 1;
        for (unsigned j = 0; ready && j < slots; ++j) {
            const char *ip = peer(i, j);
            if (ip) gfx_text(s, clients, y + 20 + 12 * n++, ip, 1, DESKTOP_ACCENT);
        }
        if (!n) gfx_text(s, clients, y + 20, ready ? "None" : on ? "Waiting" : "Off",
                         1, DESKTOP_MUTED);
    }
    gfx_text(s, DESKTOP_MARGIN, NOTE_Y,
             "Use a trusted network. FTP and Telnet send the password in plain text.", 1,
             DESKTOP_MUTED);
}
