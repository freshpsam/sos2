#include "server.h"
#include "platform.h"
#include "lwip/priv/tcp_priv.h"

enum { KEEPALIVE_IDLE_MS = 30000, KEEPALIVE_INTERVAL_MS = 5000, KEEPALIVE_COUNT = 3 };

unsigned ring_run(const struct ring *r) {
    return r->size - r->head < r->count ? r->size - r->head : r->count;
}

void ring_put(struct ring *r, const void *bytes, unsigned length) {
    unsigned tail = (r->head + r->count) % r->size, first = r->size - tail;
    if (first > length) first = length;
    memcpy(r->data + tail, bytes, first);
    memcpy(r->data, (const uint8_t *)bytes + first, length - first);
    r->count += length;
}

void ring_drop(struct ring *r, unsigned length) {
    r->head = (r->head + length) % r->size;
    r->count -= length;
}

unsigned ring_put_pbuf(struct ring *r, const struct pbuf *p) {
    unsigned length = 0;
    for (; p && r->count < r->size; p = p->next) {
        unsigned n = p->len < r->size - r->count ? p->len : r->size - r->count;
        ring_put(r, p->payload, n);
        length += n;
    }
    return length;
}

struct tcp_pcb *network_new_connection(void) { return tcp_alloc(TCP_PRIO_MIN); }

void network_listen(struct tcp_pcb **listener, bool on, u16_t port, tcp_accept_fn accept,
                    void *argument) {
    if (!on) {
        if (*listener) (void)tcp_close(*listener);
        *listener = 0;
        return;
    }
    if (*listener) return;
    struct tcp_pcb *pcb = network_new_connection();
    if (!pcb) return;
    ip_set_option(pcb, SOF_REUSEADDR);
    if (tcp_bind(pcb, IP_ANY_TYPE, port) != ERR_OK ||
        !(*listener = tcp_listen_with_backlog(pcb, 4))) {
        (void)tcp_close(pcb);
        return;
    }
    tcp_arg(*listener, argument);
    tcp_accept(*listener, accept);
}

void network_attach(struct tcp_pcb *pcb, void *argument, tcp_recv_fn receive, tcp_err_fn lost) {
    tcp_arg(pcb, argument);
    tcp_recv(pcb, receive);
    tcp_err(pcb, lost);
}

void network_close(struct tcp_pcb *pcb) {
    network_attach(pcb, 0, 0, 0);
    if (tcp_close(pcb) != ERR_OK) tcp_abort(pcb);
}

void network_taken(struct tcp_pcb *pcb, unsigned length) {
    for (unsigned n; pcb && length; length -= n) {
        n = length > UINT16_MAX ? UINT16_MAX : length;
        tcp_recved(pcb, (u16_t)n);
    }
}

int network_send(struct tcp_pcb *pcb, const void *bytes, unsigned length) {
    unsigned written = 0;
    const uint8_t *p = bytes;
    while (written < length) {
        /* tcp_sndbuf caps each write at 65535, even with window scaling. */
        unsigned room = tcp_sndbuf(pcb);
        if (!room) break;
        unsigned chunk = length - written;
        if (chunk > room) chunk = room;
        if (chunk > 16 * TCP_MSS) chunk = 16 * TCP_MSS;
        err_t error = tcp_write(pcb, p + written, (u16_t)chunk, TCP_WRITE_FLAG_COPY);
        if (error == ERR_MEM) break;
        if (error != ERR_OK) return -1;
        written += chunk;
    }
    if (written) (void)tcp_output(pcb);
    return (int)written;
}

/* As many of the held bytes as the ring has room for. */
static void pour(struct network_client *c) {
    if (!c->held) return;
    unsigned length = ring_put_pbuf(&c->in, c->held);
    if (length < c->held->tot_len) c->held = pbuf_free_header(c->held, (u16_t)length);
    else {
        pbuf_free(c->held);
        c->held = 0;
    }
}

static err_t received(void *argument, struct tcp_pcb *, struct pbuf *p, err_t error) {
    (void)error; /* always ERR_OK */
    struct network_client *c = argument;
    if (!p) c->ended = true;
    else if (c->held) return ERR_MEM; /* kept by lwIP, and offered again */
    else {
        c->held = p;
        pour(c);
    }
    return ERR_OK;
}

static void lost(void *argument, err_t) {
    struct network_client *c = argument;
    c->pcb = 0; /* lwIP has freed it */
    c->failed = true;
}

void network_client_begin(struct network_client *c, struct tcp_pcb *pcb, uint8_t *ring,
                          unsigned size) {
    *c = (struct network_client){.pcb = pcb, .in = {.data = ring, .size = size}};
    tcp_nagle_disable(pcb);
    ip_set_option(pcb, SOF_KEEPALIVE);
    pcb->keep_idle = KEEPALIVE_IDLE_MS;
    pcb->keep_intvl = KEEPALIVE_INTERVAL_MS;
    pcb->keep_cnt = KEEPALIVE_COUNT;
    network_attach(pcb, c, received, lost);
}

void network_client_reply(struct network_client *c, const void *bytes, unsigned length) {
    if (c->failed || !c->pcb) return;
    if (tcp_write(c->pcb, bytes, (u16_t)length, TCP_WRITE_FLAG_COPY) != ERR_OK) c->failed = true;
    else (void)tcp_output(c->pcb);
}

void network_client_skip(struct network_client *c, unsigned length) {
    ring_drop(&c->in, length);
    network_taken(c->pcb, length);
    pour(c);
}

bool network_client_take(struct network_client *c, uint8_t *out, unsigned length) {
    if (c->in.count < length) return false;
    for (unsigned i = 0; i < length; ++i) out[i] = c->in.data[(c->in.head + i) % c->in.size];
    network_client_skip(c, length);
    return true;
}

void network_client_end(struct network_client *c) {
    if (c->pcb) {
        /* Unread bytes would make the close a reset, which may beat the last
         * reply. */
        network_taken(c->pcb, c->in.count + (c->held ? c->held->tot_len : 0));
        network_close(c->pcb);
    }
    if (c->held) pbuf_free(c->held);
    c->pcb = 0;
    c->held = 0;
}
