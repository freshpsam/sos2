#include "telnet.h"
#include "network_server.h"
#include "page_host.h"
#include "platform.h"
#include "process.h"
#include "remote_desktop.h"

/* TCP and Telnet framing stay on CPU 0. After login, a new /bin/shell
 * process reads the terminal and supplies its own echo, like the local one.
 * Never pass the login line to Shell or echo it to the client. */
enum {
    SE = 240, IP = 244, EC = 247, EL = 248, SB = 250,
    WILL = 251, WONT = 252, DO = 253, DONT = 254, IAC = 255,
    ECHO = 1, SGA = 3, LFLOW = 33,
    LOGIN_US = 60000000, IDLE_US = 600000000,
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
    char password[REMOTE_PASSWORD_MAX + 1];
    unsigned length;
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
    if (session.pcb || session.failed || !remote_desktop_password()[0] ||
        remote_desktop_refusing())
        return ERR_MEM;
    network_configure_client(pcb);
    session.pcb = pcb;
    session.deadline = loop_time_us() + LOGIN_US;
    tcp_recv(pcb, received);
    tcp_err(pcb, lost);
    const uint8_t options[] = {IAC, WILL, ECHO, IAC, WILL, SGA, IAC, DO, SGA, IAC, DO, LFLOW};
    reply(options, sizeof(options));
    static const char prompt[] = "SOS2 Telnet (unencrypted)\r\nPassword: ";
    reply(prompt, sizeof(prompt) - 1);
    return ERR_OK;
}

static void login(void) {
    /* Count excess characters so backspace works without accepting a prefix. */
    session.password[session.length <= REMOTE_PASSWORD_MAX ? session.length : 0] = 0;
    bool ok = remote_desktop_password_right(session.password);
    memset(session.password, 0, sizeof(session.password));
    if (!ok) {
        static const char denied[] = "\r\nLogin failed\r\n";
        reply(denied, sizeof(denied) - 1);
        session.failed = true;
        return;
    }
    int32_t slot = process_terminal_open();
    if (slot < 0) {
        static const char busy[] = "\r\nShell unavailable\r\n";
        reply(busy, sizeof(busy) - 1);
        session.failed = true;
        return;
    }
    session.pid = (unsigned)slot + 1;
    session.deadline = loop_time_us() + IDLE_US;
    page_host_remote_changed();
    reply("\r\n", 2);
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
    if (session.pid) {
        session.input[(session.head + session.count++) % INPUT] = c;
    } else if (c == '\n') login();
    else if (c == 3 || c == 4) session.failed = true;
    else if (c == '\b') {
        if (session.length) --session.length;
    } else if (c >= ' ') {
        if (session.length < REMOTE_PASSWORD_MAX) session.password[session.length] = (char)c;
        if (session.length < UINT32_MAX) ++session.length;
    }
}

static void receive_step(void) {
    if (!session.pending || session.count == INPUT) return;
    if (!session.pid && remote_desktop_refusing()) return;
    uint8_t bytes[STEP];
    unsigned room = INPUT - session.count;
    unsigned n = pbuf_copy_partial(session.pending, bytes, room < STEP ? room : STEP,
                                   session.offset);
    if (session.pid) session.deadline = loop_time_us() + IDLE_US;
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
    bool on = addressed && remote_desktop_password()[0];
    network_listen(&listener, on, TELNET_PORT, accepted, 0);
    if (!session.pcb && !session.failed) return;
    if (!on || now >= session.deadline) session.failed = true;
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
    uint8_t bytes[STEP];
    if (size > STEP) size = STEP;
    if (!vm_copy_from_user(space, bytes, data, size)) return USER_EFAULT;
    int n = network_send(session.pcb, bytes, size);
    if (n < 0) {
        session.failed = true;
        return USER_EIO;
    }
    return n;
}
