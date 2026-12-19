#include "internal.h"
#include <errno.h>
#include <string.h>

int sos2_net_info(struct user_net_info *info) { return call(SYS_NET_INFO, sos2_ptr(info), 0); }

int sos2_net_open(const char *host, unsigned port) {
    return call3(SYS_NET_OPEN, sos2_ptr(host), strlen(host), port);
}

int sos2_net_close(int handle) { return call(SYS_NET_CLOSE, handle, 0); }

int sos2_net_read(int handle, void *buffer, size_t size) {
    if (size > USER_NET_IO_MAX) size = USER_NET_IO_MAX;
    return call3(SYS_NET_READ, handle, sos2_ptr(buffer), size);
}

int sos2_net_write(int handle, const void *data, size_t size) {
    if (size > USER_NET_IO_MAX) size = USER_NET_IO_MAX;
    return call3(SYS_NET_WRITE, handle, sos2_ptr(data), size);
}

int sos2_net_status(int handle, struct user_net_status *status) {
    return call(SYS_NET_STATUS, handle, sos2_ptr(status));
}
