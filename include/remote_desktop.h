#ifndef SOS2_REMOTE_DESKTOP_H
#define SOS2_REMOTE_DESKTOP_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "graphics.h"
#include "user_abi.h"

/* A VNC server (RFB 3.8, RFC 6143) on TCP port 5900. It starts automatically
 * with the shared password shown on the Remote screen. A viewer that knows
 * the password can take the place of the last.
 *
 * VNC uses DES for authentication and sends the session unencrypted.
 * All three services accept routed connections. Use trusted networks. */
enum { REMOTE_DESKTOP_PORT = 5900, REMOTE_PASSWORD_MAX = 8 };

/* desktop: the desktop's composition, XRGB8888 and never turned, which the
 * viewer is shown; the viewer's pointer names its pixels. */
void remote_desktop_init(const struct framebuffer *desktop);
/* Enable at boot. sos2.remote=PASSWORD overrides the device's saved password
 * for this boot. A device without a saved password generates one. */
void remote_desktop_boot(const char *bootargs);
/* Load/save the device password on the serialized I/O worker. */
bool remote_desktop_settings_pending(void);
void remote_desktop_settings_service(void);
/* Enable or disable VNC, FTP and Telnet together. */
bool remote_desktop_set(bool on);
/* Enabled, including while the password is pending. */
bool remote_desktop_on(void);
/* The password, or "" while it is being prepared or the server is off. */
const char *remote_desktop_password(void);
/* An authenticated viewer's address, or NULL. Read before the next address lookup. */
const char *remote_desktop_peer(void);
/* Check a plain text password (FTP and Telnet). A wrong password holds
 * off all three servers' next checks for 2 seconds. */
bool remote_desktop_password_right(const char *given);
bool remote_desktop_refusing(void);
/* The pages a viewer holds (its copy of the screen and what it has sent),
 * no process's (network_held_pages). */
unsigned remote_desktop_held_pages(void);

/* A region of source that changed, if source is the desktop: from the
 * display, as it is shown (kernel/display.c). */
void remote_desktop_damage(const struct framebuffer *source, unsigned x, unsigned y, unsigned width,
                           unsigned height);
/* The desktop has just taken a page's frame that began with this scroll, in
 * the page's coordinates, top rows down the desktop: the viewer moves the
 * pixels it has instead of receiving them again. */
void remote_desktop_scroll(const struct user_surface_scroll *, unsigned top);
/* Each network poll once lwIP runs, at the main loop's time: addressed, the
 * network has an address. */
void remote_desktop_poll(uint64_t now, bool addressed);
#endif
