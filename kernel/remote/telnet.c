#include "telnet.h"
#include "server.h"
#include "desktop/page_host.h"
#include "platform.h"
#include "process/process.h"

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
    struct network_client client;
    uint8_t received[INPUT];
    uint64_t deadline;
    unsigned pid;
    bool cr;
    enum { TEXT, COMMAND, OPTION, SUBOPTION, SUBCOMMAND } parse;
    uint8_t verb;
    struct ring input; /* for the Shell to read */
    uint8_t keys[INPUT];
} session;

static void reply(const void *bytes, unsigned size) {
    network_client_reply(&session.client, bytes, size);
}

static err_t accepted(void *, struct tcp_pcb *pcb, err_t error) {
    if (error != ERR_OK || !pcb) return ERR_VAL;
    if (session.client.pcb || session.client.failed) return ERR_MEM;
    network_client_begin(&session.client, pcb, session.received, INPUT);
    session.input = (struct ring){.data = session.keys, .size = INPUT};
    session.deadline = loop_time_us() + IDLE_US;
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
        session.client.failed = true;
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
    ring_put(&session.input, &c, 1);
}

static void receive_step(void) {
    uint8_t bytes[STEP];
    unsigned n = session.client.in.count, room = INPUT - session.input.count;
    if (n > room) n = room;
    if (n > STEP) n = STEP;
    if (!n) return;
    (void)network_client_take(&session.client, bytes, n);
    session.deadline = loop_time_us() + IDLE_US;
    for (unsigned i = 0; i < n && !session.client.failed; ++i) consume(bytes[i]);
}

void telnet_poll(uint64_t now, bool addressed) {
    struct network_client *c = &session.client;
    network_listen(&listener, addressed, TELNET_PORT, accepted, 0);
    if (!c->pcb && !c->failed) return;
    if (!addressed || now >= session.deadline || c->ended) c->failed = true;
    if (!c->failed && !session.pid) open_shell();
    if (!c->failed) receive_step();
    if (!c->failed) return;
    /* Disconnect must stop even a program that never reads another key. */
    if (session.pid) process_close(session.pid - 1);
    network_client_end(c);
    memset(&session, 0, sizeof(session));
}

const char *telnet_peer(void) {
    if (!session.pid || !session.client.pcb || session.client.failed) return 0;
    return ip4addr_ntoa(ip_2_ip4(&session.client.pcb->remote_ip));
}

void telnet_closed(unsigned pid) {
    if (session.pid != pid) return;
    session.pid = 0;
    session.client.failed = true;
    page_host_remote_changed();
}

bool telnet_pending(void) { return session.input.count != 0; }

int32_t telnet_read(unsigned pid, struct vm_space *space, user_ptr data, unsigned size) {
    if (session.pid != pid || session.client.failed) return USER_ENOSYS;
    if (!size) return USER_EINVAL;
    if (size > ring_run(&session.input)) size = ring_run(&session.input);
    if (!size) return 0;
    if (!vm_copy_to_user(space, data, session.keys + session.input.head, size)) return USER_EFAULT;
    ring_drop(&session.input, size);
    return (int32_t)size;
}

int32_t telnet_write(unsigned pid, struct vm_space *space, user_ptr data, unsigned size) {
    if (session.pid != pid || session.client.failed) return USER_ENOSYS;
    uint8_t bytes[STEP], wire[STEP * 2];
    if (size > STEP) size = STEP;
    if (!vm_copy_from_user(space, bytes, data, size)) return USER_EFAULT;
    unsigned room = tcp_sndbuf(session.client.pcb), consumed = 0, out = 0;
    while (consumed < size) {
        unsigned need = bytes[consumed] == 0xff ? 2u : 1u;
        if (out + need > room) break;
        if (bytes[consumed] == 0xff) wire[out++] = 0xff;
        wire[out++] = bytes[consumed++];
    }
    if (!out) return 0;
    int n = network_send(session.client.pcb, wire, out);
    if (n < 0) {
        session.client.failed = true;
        return USER_EIO;
    }
    if ((unsigned)n < out) return 0; /* ERR_MEM: tcp_write did not queue any bytes */
    return (int32_t)consumed;
}
