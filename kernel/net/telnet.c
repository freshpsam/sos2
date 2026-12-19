#include "telnet.h"
#include "network_server.h"
#include "page_host.h"
#include "platform.h"
#include "process.h"
#include "remote_desktop.h"

/* TCP and Telnet framing stay on CPU 0. A connection starts a new /bin/shell
 * process at once, with no login; it reads the terminal and supplies its own
 * echo, like the local one. */
enum {
    SE = 240, IP = 244, EC = 247, EL = 248, SB = 250,
    WILL = 251, WONT = 252, DO = 253, DONT = 254, IAC = 255,
    ECHO = 1, SGA = 3, LFLOW = 33,
    IDLE_US = 600000000,
    INPUT = 2048, STEP = 512
};

static struct tcp_pcb *listener;
static struct {
    struct tcp_pcb *pcb;
    struct pbuf *pending;
    unsigned offset;
    uint64_t deadline;
    unsigned pid;
    bool failed, cr;
    enum { TEXT, COMMAND, OPTION, SUBOPTION, SUBCOMMAND } parse;
    uint8_t verb;
    uint8_t input[INPUT];
    unsigned head, count;
} session;

static void reply(const void *bytes, unsigned size) {
    if (network_send(session.pcb, bytes, size) != (int)size) session.failed = true;
}

static err_t received(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t error) {
    (void)arg;
    (void)pcb;
    if (!p || error != ERR_OK) {
        if (p) pbuf_free(p);
        session.failed = true;
    } else if (!session.pending) session.pending = p;
    else {
        /* Hold only a small burst. lwIP retries the rest when Shell catches up. */
        unsigned held = session.pending->tot_len;
        if (held >= INPUT || held + p->tot_len > UINT16_MAX) return ERR_MEM;
        pbuf_cat(session.pending, p);
    }
    return ERR_OK;
}

static void lost(void *arg, err_t error) {
    (void)arg;
    (void)error;
    session.pcb = 0;
    session.failed = true;
}

static err_t accepted(void *arg, struct tcp_pcb *pcb, err_t error) {
    (void)arg;
    if (error != ERR_OK || !pcb) return ERR_VAL;
    if (session.pcb || session.failed || !remote_desktop_on()) return ERR_MEM;
    network_configure_client(pcb);
    session.pcb = pcb;
    session.deadline = loop_time_us() + IDLE_US;
    tcp_recv(pcb, received);
    tcp_err(pcb, lost);
    const uint8_t options[] = {IAC, WILL, ECHO, IAC, WILL, SGA, IAC, DO, SGA, IAC, DO, LFLOW};
    reply(options, sizeof(options));
    return ERR_OK;
}

/* From the poll, outside lwIP's callbacks. */
static void open_shell(void) {
    int32_t slot = process_terminal_open();
    if (slot < 0) {
        static const char busy[] = "Shell unavailable\r\n";
        reply(busy, sizeof(busy) - 1);
        session.failed = true;
        return;
    }
    session.pid = (unsigned)slot + 1;
    page_host_remote_changed();
}

/* RFC 854. Negotiation, suboptions and line endings can span deliveries.
 * The terminal uses ASCII. Skip unsupported suboptions through IAC SE. */
static void consume(uint8_t c) {
    switch (session.parse) {
        case SUBOPTION:
            if (c == IAC) session.parse = SUBCOMMAND;
            return;
        case SUBCOMMAND:
            session.parse = c == SE ? TEXT : SUBOPTION;
            return;
        case OPTION: {
            session.parse = TEXT;
            if (session.verb == WILL && c == LFLOW) {
                /* RFC 1372. Pass Ctrl+S and Ctrl+Q through to the editor. */
                const uint8_t off[] = {IAC, SB, LFLOW, 0, IAC, SE};
                reply(off, sizeof(off));
            } else if ((session.verb == DO && c != ECHO && c != SGA) ||
                       (session.verb == WILL && c != SGA)) {
                uint8_t no[] = {IAC, session.verb == DO ? WONT : DONT, c};
                reply(no, sizeof(no));
            }
            return;
        }
        case COMMAND:
            session.parse = TEXT;
            if (c >= WILL && c <= DONT) {
                session.verb = c;
                session.parse = OPTION;
                return;
            }
            if (c == SB) session.parse = SUBOPTION;
            if (c == EC) c = '\b';
            else if (c == IP || c == EL) c = 3; /* interrupt or cancel line */
            else return;
            break;
        case TEXT:
            if (c == IAC) {
                session.parse = COMMAND;
                return;
            }
            break;
    }
    bool after_cr = session.cr;
    session.cr = c == '\r';
    if (!c || (after_cr && c == '\n') || c > 127) return;
    if (c == '\r') c = '\n';
    if (c == 127) c = '\b';
    session.input[(session.head + session.count++) % INPUT] = c;
}

static void receive_step(void) {
    if (!session.pending || session.count == INPUT) return;
    uint8_t bytes[STEP];
    unsigned room = INPUT - session.count;
    unsigned n = pbuf_copy_partial(session.pending, bytes, room < STEP ? room : STEP,
                                   session.offset);
    session.deadline = loop_time_us() + IDLE_US;
    for (unsigned i = 0; i < n && !session.failed; ++i) consume(bytes[i]);
    session.offset += n;
    tcp_recved(session.pcb, (u16_t)n);
    if (session.offset == session.pending->tot_len) {
        pbuf_free(session.pending);
        session.pending = 0;
        session.offset = 0;
    }
}

void telnet_poll(uint64_t now, bool addressed) {
    bool on = addressed && remote_desktop_on();
    network_listen(&listener, on, TELNET_PORT, accepted, 0);
    if (!session.pcb && !session.failed) return;
    if (!on || now >= session.deadline) session.failed = true;
    if (!session.failed && !session.pid) open_shell();
    if (!session.failed) receive_step();
    if (!session.failed) return;
    /* Disconnect must stop even a program that never reads another key. */
    if (session.pid) process_web_control(session.pid - 1, false);
    if (session.pcb) {
        if (session.pending)
            tcp_recved(session.pcb, (u16_t)(session.pending->tot_len - session.offset));
        network_close(session.pcb);
    }
    if (session.pending) pbuf_free(session.pending);
    memset(&session, 0, sizeof(session));
}

void telnet_disconnect(void) {
    if (session.pcb) session.failed = true;
}

const char *telnet_peer(void) {
    if (!session.pid || !session.pcb || session.failed) return 0;
    return ip4addr_ntoa(ip_2_ip4(&session.pcb->remote_ip));
}

void telnet_closed(unsigned pid) {
    if (session.pid != pid) return;
    session.pid = 0;
    session.failed = true;
    page_host_remote_changed();
}

bool telnet_pending(void) { return session.count != 0; }

int32_t telnet_read(unsigned pid, struct vm_space *space, user_ptr data, unsigned size) {
    if (session.pid != pid || session.failed) return USER_ENOSYS;
    if (!size) return USER_EINVAL;
    if (size > session.count) size = session.count;
    if (size > INPUT - session.head) size = INPUT - session.head;
    if (!size) return 0;
    if (!vm_copy_to_user(space, data, session.input + session.head, size)) return USER_EFAULT;
    session.head = (session.head + size) % INPUT;
    session.count -= size;
    return (int32_t)size;
}

int32_t telnet_write(unsigned pid, struct vm_space *space, user_ptr data, unsigned size) {
    if (session.pid != pid || session.failed) return USER_ENOSYS;
    uint8_t bytes[STEP], wire[STEP * 2];
    if (size > STEP) size = STEP;
    if (!vm_copy_from_user(space, bytes, data, size)) return USER_EFAULT;
    unsigned room = tcp_sndbuf(session.pcb), consumed = 0, out = 0;
    while (consumed < size) {
        unsigned need = bytes[consumed] == 0xff ? 2u : 1u;
        if (out + need > room) break;
        if (bytes[consumed] == 0xff) wire[out++] = 0xff;
        wire[out++] = bytes[consumed++];
    }
    if (!out) return 0;
    int n = network_send(session.pcb, wire, out);
    if (n < 0) {
        session.failed = true;
        return USER_EIO;
    }
    if ((unsigned)n < out) return 0; /* ERR_MEM: tcp_write did not queue any bytes */
    return (int32_t)consumed;
}
