#ifndef SOS2_TELNET_H
#define SOS2_TELNET_H
#include "vm.h"

/* One Shell over Telnet with the remote desktop's switch, started on
 * connection with no login. Only that process has terminal I/O. */
enum { TELNET_PORT = 23 };
void telnet_poll(uint64_t now, bool addressed);
void telnet_disconnect(void);
const char *telnet_peer(void);
void telnet_closed(unsigned pid);
bool telnet_pending(void);
int32_t telnet_read(unsigned pid, struct vm_space *, user_ptr data, unsigned size);
int32_t telnet_write(unsigned pid, struct vm_space *, user_ptr data, unsigned size);
#endif
