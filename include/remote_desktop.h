#ifndef SOS2_REMOTE_DESKTOP_H
#define SOS2_REMOTE_DESKTOP_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "graphics.h"
#include "user_abi.h"

/* The desktop seen and used from another computer on the same network: a VNC
 * server (RFB 3.8, RFC 6143) on TCP port 5900, for any VNC viewer. Off until
 * REMOTE on the desktop's top bar turns it on, with a new password each
 * time, which is the button's label while on; off again at every start. One
 * viewer at a time: a new one that knows the password takes the place of the
 * last.
 *
 * VNC's password check is DES, and nothing after it is encrypted: for a
 * network whose computers are trusted. Only addresses on the device's own
 * subnet may connect. */
enum { REMOTE_DESKTOP_PORT = 5900, REMOTE_PASSWORD_MAX = 8, REMOTE_STATUS_MAX = 64 };

/* desktop: the desktop's composition, XRGB8888 and never turned, which the
 * viewer is shown; the viewer's pointer names its pixels. */
void remote_desktop_init(const struct framebuffer *desktop);
/* sos2.remote=PASSWORD among the boot arguments: on from the start with
 * that password of 1 to 8 characters, for unattended runs
 * (RUN_ARGS='--remote PASSWORD'); another length stops the boot. */
void remote_desktop_boot(const char *bootargs);
/* On, with a new random password, or off, which drops the viewer. False
 * when it cannot be turned on: no randomness yet for the password. */
bool remote_desktop_set(bool on);
bool remote_desktop_on(void);
/* A viewer is connected: pages then present CPU frames, which the
 * composition holds (QEMU's virgl shows GPU frames past it; a page open
 * there gives up its GPU, for as long as it stays open). */
bool remote_desktop_viewing(void);
/* The password while on, else "". */
const char *remote_desktop_password(void);
/* The desktop's status line while a viewer is connected, with its address;
 * false without one. The address a viewer connects to is in the Wi-Fi
 * screen's status. */
bool remote_desktop_status(char out[REMOTE_STATUS_MAX]);
/* The pages a viewer holds (its copy of the screen and what it has sent),
 * no process's (kernel/protection/process.c's leak check). */
unsigned remote_desktop_held_pages(void);

/* A region of source that changed, if source is the desktop: from the
 * display, as it is shown (kernel/display.c). */
void remote_desktop_damage(const struct framebuffer *source, unsigned x, unsigned y, unsigned width,
                           unsigned height);
/* The desktop has just taken a page's frame that began with this scroll, in
 * the page's coordinates, top rows down the desktop: the viewer moves the
 * pixels it has instead of receiving them again. */
void remote_desktop_scroll(const struct user_pixel_scroll *, unsigned top);
/* Each network poll once lwIP runs, at the main loop's time: addressed, the
 * network has an address. */
void remote_desktop_poll(uint64_t now, bool addressed);
#endif
