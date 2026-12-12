#ifndef SOS2_FILE_SERVER_H
#define SOS2_FILE_SERVER_H
#include <stdbool.h>

/* Access to files from another computer through an FTP server
 * (RFC 959, with RFC 2428's and RFC 3659's additions) on TCP port 21. It is
 * on while the remote desktop is (include/remote_desktop.h), takes its
 * password with any user name and sees the persistent tree and boot files.
 * Private /tmp directories and the browser session are never exported.
 * Passive transfers connect to FILE_SERVER_DATA_PORT plus the session's
 * number, below the ports lwIP gives the connections the device opens. As
 * with VNC, nothing is encrypted. */
enum { FILE_SERVER_PORT = 21, FILE_SERVER_DATA_PORT = 40000, FILE_SERVER_SESSIONS = 4 };

/* At boot, after the file system. */
void file_server_init(void);
/* Each network poll once lwIP runs: addressed, the network has an address. */
void file_server_poll(bool addressed);
/* Mark all current sessions for closure at the next network poll. */
void file_server_disconnect(void);
/* The authenticated client in this slot, or NULL. */
const char *file_server_peer(unsigned slot);
/* The file work, a step at a time on the serialized I/O worker. */
bool file_server_pending(void);
void file_server_service(void);
/* The pages the sessions hold (their buffers and open files), no process's
 * (network_held_pages). */
unsigned file_server_held_pages(void);
#endif
