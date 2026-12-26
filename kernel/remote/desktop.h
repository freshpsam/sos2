#ifndef SOS2_REMOTE_DESKTOP_H
#define SOS2_REMOTE_DESKTOP_H
#include <stdbool.h>
#include <stdint.h>
#include "desktop/graphics.h"
#include "user_abi.h"

/* A VNC server (RFB 3.8, RFC 6143) on TCP port 5900. It starts automatically
 * and asks for no password (security type None). A new viewer takes the
 * place of the last.
 *
 * VNC, FTP and Telnet send everything unencrypted and accept routed
 * connections: anyone who can reach the address has full access. */
enum { REMOTE_DESKTOP_PORT = 5900 };

/* desktop: the desktop's composition, XRGB8888 and never turned, which the
 * viewer is shown at its own pixels; the viewer's pointer names them, which
 * the desktop's coordinates spread over (its columns and rows). */
void remote_desktop_init(const struct framebuffer *desktop);
/* Between polls, after resizing the composition. The RFB handshake gives
 * the viewer its geometry, so an existing viewer has to reconnect. */
void remote_desktop_resize(void);
/* All three remote services require a usable desktop at startup. */
bool remote_desktop_available(void);
/* The viewer's address, or NULL. Read before the next address lookup. */
const char *remote_desktop_peer(void);
/* Whether a viewer is currently connected. */
bool remote_desktop_connected(void);
/* The pages a viewer holds (its copy of the screen, what it has sent, what
 * goes to it and its zlib stream), no process's (network_held_pages). */
unsigned remote_desktop_held_pages(void);

/* A region of source that changed, if source is the desktop: from the
 * display, as it is shown (kernel/desktop/display.c). */
void remote_desktop_damage(const struct framebuffer *source, unsigned x, unsigned y, unsigned width,
                           unsigned height);
/* The desktop has just taken a page's frame that began with this scroll, in
 * the page's coordinates, top rows down the desktop: the viewer moves the
 * pixels it has instead of receiving them again. */
void remote_desktop_scroll(const struct user_surface_scroll *, unsigned top);
/* Each network poll once lwIP runs, at the main loop's time: addressed, the
 * network has an address. */
void remote_desktop_poll(uint64_t now, bool addressed);
/* The viewer's update has work the next poll can do, not only bytes waiting
 * for TCP: CPU 0 keeps polling. */
bool remote_desktop_busy(void);
/* The viewer has an update or TCP bytes in flight: poll the NIC sooner so
 * ACKs and send-buffer space wake transmission promptly. */
bool remote_desktop_waiting(void);
#endif
