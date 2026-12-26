#ifndef SOS2_NETWORK_SERVER_H
#define SOS2_NETWORK_SERVER_H
#include <stdbool.h>
#include <stdint.h>
#include "lwip/tcp.h"

/* What the kernel's VNC, FTP and Telnet servers share of lwIP's raw TCP,
 * on CPU 0 in the network poll (kernel/remote/server.c), and the rings
 * that the pages' sockets hold their bytes in too. */

/* Bytes in the order they came, around a buffer of size bytes. */
struct ring {
    uint8_t *data;
    unsigned size, head, count;
};
/* The bytes at the head, up to the buffer's end. */
unsigned ring_run(const struct ring *);
void ring_put(struct ring *, const void *bytes, unsigned length);
void ring_drop(struct ring *, unsigned length);
/* As many of p's bytes as there is room for: how many. */
unsigned ring_put_pbuf(struct ring *, const struct pbuf *p);

/* A connection to connect with, 0 while none is free. It starts at the
 * lowest priority, as all of the servers' do: a new one at lwIP's usual
 * priority takes the place of one below it, which could be the session's own
 * control connection. */
struct tcp_pcb *network_new_connection(void);
/* *listener open on port while on, for any address, and closed otherwise;
 * an open that fails is tried again at the next call. Its port opens again
 * while the last connections still wait out their two minutes, and the
 * connections it accepts inherit that. */
void network_listen(struct tcp_pcb **listener, bool on, u16_t port, tcp_accept_fn accept,
                    void *argument);
/* The callbacks of a connection, all gone with a null argument: lwIP calls
 * nothing more for it. */
void network_attach(struct tcp_pcb *pcb, void *argument, tcp_recv_fn receive, tcp_err_fn lost);
/* A connection given up: detached and closed, or reset when lwIP has no room
 * for the close. */
void network_close(struct tcp_pcb *pcb);
/* Bytes taken from a connection, which opens its window as far again. */
void network_taken(struct tcp_pcb *pcb, unsigned length);
/* As much of bytes as pcb's send buffer takes, queued and sent: how many, or
 * -1 once the connection failed. None while lwIP's queue is full: it empties
 * as the peer acknowledges. */
int network_send(struct tcp_pcb *pcb, const void *bytes, unsigned length);

/* A server's client: what it sent stays in the ring, not told to TCP, until
 * the server takes it. One delivery the ring has no room for is held beside
 * it: lwIP offers refused ones again only four times a second. */
struct network_client {
    struct tcp_pcb *pcb; /* 0 once lost */
    struct ring in;
    struct pbuf *held;
    bool ended;  /* the client's FIN */
    bool failed; /* lost, or given up by the server, which then ends it */
};
/* A connection just accepted, without Nagle's delay and with keepalives to
 * detect a vanished client. */
void network_client_begin(struct network_client *, struct tcp_pcb *pcb, uint8_t *ring,
                          unsigned size);
/* All of bytes sent, or the client has failed. */
void network_client_reply(struct network_client *, const void *bytes, unsigned length);
/* The first length bytes received, once so many are; and the same passed over. */
bool network_client_take(struct network_client *, uint8_t *out, unsigned length);
void network_client_skip(struct network_client *, unsigned length);
void network_client_end(struct network_client *);
#endif
