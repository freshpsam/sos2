#ifndef SOS2_NETWORK_H
#define SOS2_NETWORK_H
#include "boot/devices.h"
#include "memory/vm.h"
void network_init(const struct platform_devices *);
void network_poll(void);
/* Current IPv4 address for display, or NULL. Uses lwIP's shared text buffer. */
const char *network_address(void);
uint64_t network_poll_deadline(uint64_t now);
/* The device is online, but the network stack waits for randomness. */
bool network_startup_pending(void);
bool network_service_pending(void);
void network_service_work(void);
void network_close_process(unsigned pid);
/* The pages the kernel's network servers hold (the remote desktop's and the
 * file server's), no process's (kernel/process/process.c's leak check). */
unsigned network_held_pages(void);
int32_t network_call(unsigned pid, struct vm_space *, unsigned call, user_ptr a, user_ptr b,
                     user_ptr c);
#endif
