#ifndef SOS2_NETWORK_SERVER_H
#define SOS2_NETWORK_SERVER_H
#include <stdbool.h>
#include <stdint.h>
#include "lwip/tcp.h"

/* What the kernel's VNC, FTP and Telnet servers share of lwIP's raw TCP,
 * on CPU 0 in the network poll (kernel/net/network.c). */

/* *listener open on port while on, for any address, and closed otherwise;
 * an open that fails is tried again at the next call. Its port opens again
 * while the last connections still wait out their two minutes, and the
 * connections it accepts inherit that. */
void network_listen(struct tcp_pcb **listener, bool on, u16_t port, tcp_accept_fn accept,
                    void *argument);
/* Disable Nagle's delay and use keepalives to detect a vanished client. */
void network_configure_client(struct tcp_pcb *pcb);
/* A connection's callbacks gone: lwIP calls nothing more for it. */
void network_detach(struct tcp_pcb *pcb);
/* A connection given up: detached and closed, or reset when lwIP has no room
 * for the close. */
void network_close(struct tcp_pcb *pcb);
/* As many of p's bytes as a ring of size bytes has room for, put after the
 * count from head: how many. */
unsigned network_ring_put(uint8_t *ring, unsigned size, unsigned head, unsigned count,
                          const struct pbuf *p);
/* As much of bytes as pcb's send buffer takes, queued and sent: how many, or
 * -1 once the connection failed. None while lwIP's queue is full: it empties
 * as the peer acknowledges. */
int network_send(struct tcp_pcb *pcb, const void *bytes, unsigned length);
#endif
