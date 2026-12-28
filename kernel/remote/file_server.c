#include "ftp.h"
#include "desktop/page_host.h"
#include "platform.h"
#include "memory/page_alloc.h"
#include "memory/vm.h"
#include "lwip/def.h"

/* The FTP server's sessions, commands and connections (ftp.h). */
enum {
    /* Commands wait while lwIP's send queue has less room than this, in
     * segments and bytes, so that the longest reply (MLST's) and a
     * transfer's last after it fit: one refused ends the session. */
    REPLY_SEGMENTS = 4,
    REPLY_BYTES = 512,
    RING_PAGES = PAGES(RING_BYTES),
    COMMANDS_PER_POLL = 8,
    LOGIN_US = 60000000,
    IDLE_US = 600000000,
    CONNECT_US = 30000000
};

_Static_assert(COMMAND_BYTES > LINE_MAX, "a whole line and its end fit");
_Static_assert(MEMP_NUM_TCP_PCB_LISTEN >= 3 + SESSIONS,
               "VNC, FTP, Telnet and one data listener per FTP session");

struct ftp ftp CPU_PRIVATE;

static u16_t data_port(const struct session *s) {
    return (u16_t)(FILE_SERVER_DATA_PORT + (s - ftp.sessions));
}

static void reply(struct session *s, const char *text) {
    network_client_reply(&s->client, text, strlen(text));
}

/* Room in lwIP's send queue for replies (REPLY_SEGMENTS). */
static bool can_reply(const struct session *s) {
    return s->client.pcb && tcp_sndqueuelen(s->client.pcb) <= TCP_SND_QUEUELEN - REPLY_SEGMENTS &&
           tcp_sndbuf(s->client.pcb) >= REPLY_BYTES;
}

static bool same(const char *a, const char *b) { return !strcmp(a, b); }

/* A path in a reply, its quotes doubled (RFC 959's 257). */
static char *quoted(char *out, const char *path) {
    *out++ = '"';
    for (; *path; ++path) {
        if (*path == '"') *out++ = '"';
        *out++ = *path;
    }
    *out++ = '"';
    *out = 0;
    return out;
}

static const char *error_text(int32_t error) {
    switch (error) {
        case USER_ENOENT: return "550 No such file or directory\r\n";
        case USER_EEXIST: return "550 File exists\r\n";
        case USER_ENOTDIR: return "550 Not a directory\r\n";
        case USER_EISDIR: return "550 Is a directory\r\n";
        case USER_ENOTEMPTY: return "550 Directory not empty\r\n";
        case USER_EROFS: return "550 Read-only file system\r\n";
        case USER_EXDEV: return "550 Not on the same volume\r\n";
        case USER_EBUSY: return "550 A volume's root stays\r\n";
        case USER_ENODEV: return "550 Volume unavailable\r\n";
        case USER_EINVAL: return "550 Invalid argument\r\n";
        case USER_ENOSPC: return "552 No space left on device\r\n";
        case USER_EFBIG: return "552 File too large\r\n";
        case USER_ENAMETOOLONG: return "553 File name too long\r\n";
        case USER_EMFILE:
        case USER_ENOMEM: return "451 Out of memory\r\n";
        default: return "451 Input/output error\r\n";
    }
}

/* The ring emptied, its bytes told to TCP as taken. */
static void ring_clear(struct session *s) {
    network_taken(s->data, s->ring.count + s->written);
    s->ring.head = s->ring.count = s->written = 0;
}

static void ask(struct session *s, enum request request, void (*then)(struct session *)) {
    s->request = request;
    s->done = false;
    s->then = then;
}

/* The data connection. */

static err_t data_received(void *argument, struct tcp_pcb *pcb, struct pbuf *p, err_t error) {
    (void)error; /* always ERR_OK */
    struct session *s = argument;
    if (!p) { /* the client's FIN */
        s->data_ended = true;
        return ERR_OK;
    }
    /* What comes while the server sends goes nowhere; otherwise it is an
     * upload's, maybe ahead of its STOR. */
    if (s->transfer != NO_TRANSFER && s->transfer != STORE) {
        tcp_recved(pcb, p->tot_len);
        pbuf_free(p);
        return ERR_OK;
    }
    if (p->tot_len > ring_room(s)) return ERR_MEM;
    ring_put_pbuf(&s->ring, p);
    pbuf_free(p);
    return ERR_OK;
}

static void data_failed(void *argument, err_t) {
    struct session *s = argument;
    s->data = 0; /* lwIP has freed it */
    s->data_lost = true;
}

static err_t data_connected(void *argument, struct tcp_pcb *, err_t error) {
    (void)error; /* always ERR_OK */
    ((struct session *)argument)->data_state = OPEN;
    return ERR_OK;
}

static void data_attach(struct session *s, struct tcp_pcb *pcb, enum data data_state) {
    s->data = pcb;
    s->data_state = data_state;
    network_attach(pcb, s, data_received, data_failed);
}

/* A passive connection: the client's, once. lwIP aborts one refused. */
static err_t data_accepted(void *argument, struct tcp_pcb *pcb, err_t error) {
    struct session *s = argument;
    if (error != ERR_OK || !pcb) return ERR_VAL;
    if (s->data || s->data_state != LISTENING || !ip4_addr_eq(ip_2_ip4(&pcb->remote_ip), &s->peer))
        return ERR_MEM;
    data_attach(s, pcb, OPEN);
    return ERR_OK;
}

/* Graceful, a close sends what is queued, then FIN; false while lwIP has no
 * room for it, to try again. Any received bytes not yet taken would make it
 * a reset instead. Bytes it brought ahead of a STOR that never came, or was
 * refused, go with it. */
static bool data_close(struct session *s, bool graceful) {
    if (s->listener) {
        (void)tcp_close(s->listener);
        s->listener = 0;
    }
    if (s->data) {
        network_attach(s->data, 0, 0, 0);
        if (!graceful) tcp_abort(s->data);
        else {
            network_taken(s->data, s->written);
            s->written = 0;
            if (tcp_close(s->data) != ERR_OK) {
                data_attach(s, s->data, s->data_state);
                return false;
            }
        }
        s->data = 0;
    }
    s->data_state = NO_DATA;
    s->data_ended = s->data_lost = false;
    if (!s->transfer) ring_clear(s);
    return true;
}

static bool data_listen(struct session *s) {
    (void)data_close(s, false);
    network_listen(&s->listener, true, data_port(s), data_accepted, s);
    if (!s->listener) return false;
    s->data_state = LISTENING;
    return true;
}

/* PORT's or EPRT's connection, made once the transfer is under way. */
static void data_connect(struct session *s) {
    struct tcp_pcb *pcb = network_new_connection();
    if (!pcb) return; /* tried again at the next poll, until the deadline */
    ip_addr_t to;
    ip_addr_copy_from_ip4(to, s->peer);
    if (tcp_connect(pcb, &to, s->active_port, data_connected) != ERR_OK) {
        (void)tcp_close(pcb);
        return;
    }
    data_attach(s, pcb, CONNECTING);
}

/* Transfers. */

static void transfer_reset(struct session *s) {
    s->transfer = NO_TRANSFER;
    s->ending = 0;
    s->error = 0;
    s->truncate = false;
    ring_clear(s);
}

/* The transfer ends with text, sent once its file is closed: whole, its
 * data connection closes; otherwise it is reset. */
static void transfer_end(struct session *s, const char *text, bool whole) {
    if (!data_close(s, whole)) return; /* tried again at the next poll */
    s->ending = text;
}

/* The transfer's file is closed, a STORE's with its result: its last reply.
 * An upload is saved once its file closes. */
static void transfer_closed(struct session *s) {
    const char *text = s->ending;
    if (s->transfer == STORE && s->result < 0 && text[0] == '2') text = error_text(s->result);
    transfer_reset(s);
    reply(s, text);
}

static void transfer_step(struct session *s) {
    if (!s->transfer || s->request) return; /* opening or closing its file */
    if (s->ending) {
        if (s->running) return;
        if (s->handle) ask(s, CLOSE_FILE, transfer_closed);
        else transfer_closed(s);
        return;
    }
    if (s->data_state == ACTIVE) data_connect(s);
    if (s->data_state != OPEN) {
        if (s->data_lost || loop_time_us() >= s->data_deadline)
            transfer_end(s, "425 Cannot open data connection\r\n", false);
        return;
    }
    if (s->listener) {
        (void)tcp_close(s->listener);
        s->listener = 0;
    }
    if (s->error) {
        transfer_end(s, error_text(s->error), false);
        return;
    }
    if (s->data_lost) {
        transfer_end(s, "426 Connection closed; transfer aborted\r\n", false);
        return;
    }
    if (s->transfer == STORE) {
        if (s->written) s->deadline = loop_time_us() + IDLE_US;
        network_taken(s->data, s->written);
        s->written = 0;
        /* An empty upload empties its file too. */
        if (s->data_ended && !s->ring.count && !s->running && !s->truncate)
            transfer_end(s, "226 Transfer complete\r\n", true);
        return;
    }
    /* What the client sent ahead stays out of what is sent. */
    while (s->ring.count) {
        int sent = network_send(s->data, s->ring.data + s->ring.head, ring_run(&s->ring));
        if (sent < 0) {
            transfer_end(s, "426 Connection failed; transfer aborted\r\n", false);
            return;
        }
        if (!sent) break;
        ring_drop(&s->ring, (unsigned)sent);
        s->deadline = loop_time_us() + IDLE_US;
    }
    if (!s->ring.count && !s->handle) transfer_end(s, "226 Transfer complete\r\n", true);
}

/* Commands. */

static void open_done(struct session *s) {
    if (s->result < 0) {
        (void)data_close(s, false);
        transfer_reset(s);
        reply(s, error_text(s->result));
        return;
    }
    s->data_deadline = loop_time_us() + CONNECT_US;
    reply(s, s->data_state == OPEN ? "125 Data connection open; transfer starting\r\n"
                                   : "150 Opening data connection\r\n");
}

/* argument's path, from the working directory, into s->path; false, with
 * the reply, when there is none or it is too long. */
static bool target(struct session *s, const char *argument) {
    if (!argument[0]) reply(s, "501 A path is needed\r\n");
    else if (!ftp_resolve(s->cwd, argument, s->path)) reply(s, error_text(USER_ENAMETOOLONG));
    else return true;
    return false;
}

static void start_transfer(struct session *s, enum transfer kind, const char *argument) {
    if (s->data_state == NO_DATA) {
        reply(s, "425 Use PORT or PASV first\r\n");
        return;
    }
    if (kind != RETRIEVE && kind != STORE) {
        /* ls's options, which clients send with LIST; no path, the working
         * directory. */
        if (argument[0] == '-') {
            while (*argument && *argument != ' ') ++argument;
            while (*argument == ' ') ++argument;
        }
        if (!argument[0]) argument = ".";
    }
    if (!target(s, argument)) return;
    s->transfer = kind;
    if (kind != STORE) ring_clear(s);
    ask(s, OPEN_FILE, open_done);
}

static void cwd_done(struct session *s) { reply(s, "250 Directory changed\r\n"); }

static void size_done(struct session *s) {
    char text[32];
    if (s->info.type == USER_PATH_DIRECTORY) reply(s, error_text(USER_EISDIR));
    else {
        strcpy(decimal(stpcpy(text, "213 "), s->info.size), "\r\n");
        reply(s, text);
    }
}

static void facts_done(struct session *s) {
    char text[64 + 2 * PATH_BYTES];
    char *out = stpcpy(stpcpy(stpcpy(text, "250-Listing "), s->path), "\r\n ");
    out = ftp_facts(out, s->info.type == USER_PATH_DIRECTORY, s->info.size);
    stpcpy(stpcpy(out, s->path), "\r\n250 End\r\n");
    reply(s, text);
}

static void rename_from_done(struct session *s) {
    strcpy(s->from, s->path);
    s->renaming = true;
    reply(s, "350 Ready for RNTO\r\n");
}

static void made_done(struct session *s) {
    char text[32 + 2 * PATH_BYTES];
    stpcpy(quoted(stpcpy(text, "257 "), s->path), " created\r\n");
    reply(s, text);
}

static void changed_done(struct session *s) { reply(s, "250 Done\r\n"); }

/* A path command: its file work, then its reply. */
static void path_command(struct session *s, const char *argument, enum request request,
                         void (*then)(struct session *)) {
    if (target(s, argument)) ask(s, request, then);
}

static bool number_in(const char **text, uint32_t limit, uint32_t *out) {
    const char *p = *text;
    uint64_t value = 0;
    if (*p < '0' || *p > '9') return false;
    while (*p >= '0' && *p <= '9') {
        value = value * 10 + (unsigned)(*p++ - '0');
        if (value > limit) return false;
    }
    *text = p;
    *out = (uint32_t)value;
    return true;
}

/* PORT's h1,h2,h3,h4,p1,p2 or EPRT's |1|address|port|; the client may only
 * name itself. */
static void port_command(struct session *s, const char *argument, bool extended) {
    uint32_t parts[6] = {0}, port = 0;
    const char *p = argument;
    bool good = true;
    if (extended) {
        char delimiter = p[0];
        if (delimiter && p[1] == '2' && p[2] == delimiter) {
            reply(s, "522 Network protocol not supported, use (1)\r\n");
            return;
        }
        good = delimiter && p[1] == '1' && p[2] == delimiter;
        if (good) p += 3;
        for (unsigned i = 0; good && i < 4; ++i)
            good = number_in(&p, 255, &parts[i]) && *p++ == (i < 3 ? '.' : delimiter);
        good = good && number_in(&p, 65535, &port) && *p++ == delimiter && !*p;
    } else {
        for (unsigned i = 0; good && i < 6; ++i)
            good = number_in(&p, 255, &parts[i]) && (i < 5 ? *p++ == ',' : !*p);
        port = parts[4] << 8 | parts[5];
    }
    if (!good) {
        reply(s, extended ? "501 Bad EPRT\r\n" : "501 Bad PORT\r\n");
        return;
    }
    ip4_addr_t address;
    IP4_ADDR(&address, parts[0], parts[1], parts[2], parts[3]);
    if (!port || !ip4_addr_eq(&address, &s->peer)) {
        reply(s, "500 Only the client's own address\r\n");
        return;
    }
    (void)data_close(s, false);
    s->active_port = (uint16_t)port;
    s->data_state = ACTIVE;
    reply(s, extended ? "200 EPRT command successful\r\n" : "200 PORT command successful\r\n");
}

static void passive_command(struct session *s, bool extended) {
    char text[64], *out;
    if (!data_listen(s)) {
        reply(s, "425 Cannot open a data port\r\n");
        return;
    }
    if (!s->client.pcb) return; /* lost */
    unsigned port = data_port(s);
    if (extended) out = decimal(stpcpy(text, "229 Entering Extended Passive Mode (|||"), port);
    else {
        const ip4_addr_t *local = ip_2_ip4(&s->client.pcb->local_ip);
        out = stpcpy(text, "227 Entering Passive Mode (");
        for (unsigned i = 0; i < 4; ++i)
            out = stpcpy(decimal(out, ip4_addr_get_byte(local, i)), ",");
        out = decimal(stpcpy(decimal(out, port >> 8), ","), port & 255);
    }
    stpcpy(out, extended ? "|)\r\n" : ")\r\n");
    reply(s, text);
}

static const char features[] = "211-Features:\r\n EPRT\r\n EPSV\r\n MLST type*;size*;\r\n PASV\r\n"
                               " REST STREAM\r\n SIZE\r\n UTF8\r\n211 End\r\n";

static void execute(struct session *s, const char *verb, const char *argument) {
    /* RNTO and RETR or STOR follow RNFR and REST at once, or not at all. */
    bool renaming = s->renaming;
    uint32_t restart = s->restart;
    s->renaming = false;
    s->restart = 0;
    if (same(verb, "QUIT")) {
        reply(s, "221 Goodbye\r\n");
        s->client.failed = true;
    } else if (same(verb, "NOOP")) reply(s, "200 OK\r\n");
    else if (same(verb, "SYST")) reply(s, "215 UNIX Type: L8\r\n");
    else if (same(verb, "FEAT")) reply(s, features);
    else if (same(verb, "HELP"))
        reply(s, "214 ABOR APPE CDUP CWD DELE EPRT EPSV FEAT LIST MKD MLSD MLST NLST NOOP OPTS "
                 "PASS PASV PORT PWD QUIT REST RETR RMD RNFR RNTO SIZE STAT STOR SYST TYPE "
                 "USER\r\n");
    else if (same(verb, "OPTS"))
        reply(s, !lwip_strnicmp(argument, "utf8", 4)   ? "200 Always in UTF8 mode\r\n"
                 : !lwip_strnicmp(argument, "mlst", 4) ? "200 MLST OPTS type;size;\r\n"
                                                       : "501 Option not understood\r\n");
    else if (same(verb, "AUTH") || same(verb, "PBSZ") || same(verb, "PROT"))
        reply(s, "502 No TLS\r\n");
    else if (same(verb, "USER") || same(verb, "PASS")) {
        /* No password: any user name logs in at once (RFC 959's 230 to USER). */
        if (s->phase == READY) reply(s, "230 Already logged in\r\n");
        else if (!(s->ring.data = vm_cpu_alloc(RING_PAGES))) {
            reply(s, "421 Out of memory\r\n");
            s->client.failed = true;
        } else {
            s->ring.size = RING_BYTES;
            s->phase = READY;
            page_host_remote_changed();
            s->deadline = loop_time_us() + IDLE_US;
            reply(s, "230 Logged in\r\n");
        }
    } else if (s->phase != READY) reply(s, "530 Please log in with USER\r\n");
    else if (same(verb, "ABOR")) {
        if (!s->transfer) reply(s, "225 No transfer to abort\r\n");
        else transfer_end(s, "426 Transfer aborted\r\n226 Abort successful\r\n", false);
    } else if (same(verb, "STAT"))
        reply(s, argument[0] ? "502 Command not implemented\r\n"
                 : s->transfer ? "211 Transferring\r\n"
                               : "211 Logged in\r\n");
    else if (same(verb, "PWD") || same(verb, "XPWD")) {
        char text[48 + 2 * PATH_BYTES];
        stpcpy(quoted(stpcpy(text, "257 "), s->cwd), " is the current directory\r\n");
        reply(s, text);
    } else if (same(verb, "CWD") || same(verb, "XCWD"))
        path_command(s, argument, CHANGE_DIRECTORY, cwd_done);
    else if (same(verb, "CDUP") || same(verb, "XCUP"))
        path_command(s, "..", CHANGE_DIRECTORY, cwd_done);
    else if (same(verb, "TYPE")) {
        char type = (char)(argument[0] & ~32);
        reply(s, type == 'A' || type == 'I' || type == 'L' ? "200 Type set\r\n"
                                                         : "504 Type not supported\r\n");
    } else if (same(verb, "MODE"))
        reply(s, (argument[0] & ~32) == 'S' && !argument[1] ? "200 Mode set\r\n"
                                                           : "504 Mode not supported\r\n");
    else if (same(verb, "STRU"))
        reply(s, (argument[0] & ~32) == 'F' && !argument[1] ? "200 Structure set\r\n"
                                                           : "504 Structure not supported\r\n");
    else if (same(verb, "PASV")) passive_command(s, false);
    else if (same(verb, "EPSV")) {
        if (!argument[0] || same(argument, "1")) passive_command(s, true);
        else if (!lwip_stricmp(argument, "all")) reply(s, "200 EPSV ALL\r\n");
        else reply(s, "522 Network protocol not supported, use (1)\r\n");
    } else if (same(verb, "PORT")) port_command(s, argument, false);
    else if (same(verb, "EPRT")) port_command(s, argument, true);
    else if (same(verb, "REST")) {
        const char *p = argument;
        uint32_t offset;
        if (!number_in(&p, INT32_MAX, &offset) || *p) reply(s, "501 Bad offset\r\n");
        else {
            char text[48];
            s->restart = offset;
            strcpy(decimal(stpcpy(text, "350 Restarting at "), offset), "\r\n");
            reply(s, text);
        }
    } else if (same(verb, "RETR") || same(verb, "STOR") || same(verb, "APPE")) {
        s->append = verb[0] == 'A';
        s->offset = restart;
        start_transfer(s, verb[0] == 'R' ? RETRIEVE : STORE, argument);
    } else if (same(verb, "LIST")) start_transfer(s, LIST, argument);
    else if (same(verb, "NLST")) start_transfer(s, NAMES, argument);
    else if (same(verb, "MLSD")) start_transfer(s, FACTS, argument);
    else if (same(verb, "MLST")) path_command(s, argument[0] ? argument : ".", INFO, facts_done);
    else if (same(verb, "SIZE")) path_command(s, argument, INFO, size_done);
    else if (same(verb, "DELE")) path_command(s, argument, REMOVE_FILE, changed_done);
    else if (same(verb, "RMD") || same(verb, "XRMD"))
        path_command(s, argument, REMOVE_DIRECTORY, changed_done);
    else if (same(verb, "MKD") || same(verb, "XMKD")) path_command(s, argument, MAKE, made_done);
    else if (same(verb, "RNFR")) path_command(s, argument, INFO, rename_from_done);
    else if (same(verb, "RNTO")) {
        if (!renaming) reply(s, "503 RNFR first\r\n");
        else path_command(s, argument, RENAME, changed_done);
    } else if (same(verb, "ALLO") || same(verb, "ACCT")) reply(s, "202 Not needed\r\n");
    else reply(s, "502 Command not implemented\r\n");
}

/* The next whole line into s->line, Telnet's commands (IAC and the byte
 * after it, as clients send them before ABOR) and its CR left out. A line
 * passed over is answered, so each waits for room (can_reply). */
static bool next_line(struct session *s) {
    const struct ring *in = &s->client.in;
    while (can_reply(s)) {
        unsigned end = 0;
        while (end < in->count && s->received[(in->head + end) % COMMAND_BYTES] != '\n') ++end;
        if (end == in->count) {
            if (in->count <= LINE_MAX) return false;
            if (!s->overlong) reply(s, "500 Line too long\r\n");
            s->overlong = true;
            network_client_skip(&s->client, in->count);
            continue;
        }
        if (s->overlong || end > LINE_MAX) {
            if (!s->overlong) reply(s, "500 Line too long\r\n");
            s->overlong = false;
            network_client_skip(&s->client, end + 1);
            continue;
        }
        unsigned length = 0;
        bool bad = false;
        for (unsigned i = 0; i < end; ++i) {
            uint8_t byte = s->received[(in->head + i) % COMMAND_BYTES];
            if (byte == 255 && i + 1 < end) {
                byte = s->received[(in->head + ++i) % COMMAND_BYTES];
                if (byte >= 251 && byte <= 254 && i + 1 < end) ++i; /* IAC WILL/WONT/DO/DONT opt */
                if (byte != 255) continue; /* IAC IAC is the byte 255 */
            }
            s->line[length++] = (char)byte;
        }
        if (length && s->line[length - 1] == '\r') --length;
        s->line[length] = 0;
        network_client_skip(&s->client, end + 1);
        for (unsigned i = 0; i < length; ++i)
            if ((unsigned char)s->line[i] < 0x20 || (unsigned char)s->line[i] == 0x7f) bad = true;
        if (bad) {
            reply(s, "501 Bad characters\r\n");
            continue;
        }
        s->line_ready = true;
        return true;
    }
    return false;
}

static void commands(struct session *s) {
    /* Each waits for room for its reply: a client that sends many at once
     * is slowed by TCP's window, its lines kept. */
    for (unsigned n = 0; n < COMMANDS_PER_POLL && !s->client.failed && can_reply(s); ++n) {
        if (s->request) {
            if (!s->done) return;
            s->request = NO_REQUEST;
            /* A transfer's file has its own answer to an error. */
            if (s->result < 0 && !s->transfer) reply(s, error_text(s->result));
            else s->then(s);
            continue;
        }
        if (!s->line_ready && !next_line(s)) {
            /* After the client's FIN, the session ends once its last line
             * is answered (can_reply: none waits for room) and no transfer
             * runs. */
            if (s->client.ended && !s->transfer && can_reply(s)) s->client.failed = true;
            return;
        }
        char verb[5];
        unsigned length = 0;
        while (length < 4 && s->line[length] && s->line[length] != ' ') {
            verb[length] = (char)(s->line[length] & ~32);
            ++length;
        }
        verb[length] = 0;
        const char *argument = s->line + length;
        if (*argument == ' ') ++argument;
        /* During a transfer only these, and none while its last reply
         * waits; the rest, QUIT too, wait for its end and that reply. */
        if (s->transfer &&
            (s->ending || (!same(verb, "ABOR") && !same(verb, "STAT") && !same(verb, "NOOP"))))
            return;
        s->line_ready = false;
        if (s->phase == READY) s->deadline = loop_time_us() + IDLE_US;
        if (!length || (s->line[length] && s->line[length] != ' '))
            reply(s, "500 Unknown command\r\n");
        else execute(s, verb, argument);
    }
}

/* Sessions. */

/* Take a control connection while a session is free. Its peer also owns
 * the session's active and passive data connections. */
static err_t control_accepted(void *, struct tcp_pcb *pcb, err_t error) {
    if (error != ERR_OK || !pcb) return ERR_VAL;
    struct session *s = 0;
    for (unsigned i = 0; i < SESSIONS && !s; ++i)
        if (ftp.sessions[i].phase == FREE) s = &ftp.sessions[i];
    if (!s) return ERR_MEM;
    memset(s, 0, sizeof(*s));
    ++ftp.open;
    network_client_begin(&s->client, pcb, s->received, COMMAND_BYTES);
    s->phase = USER;
    s->deadline = loop_time_us() + LOGIN_US;
    ip4_addr_copy(s->peer, *ip_2_ip4(&pcb->remote_ip));
    strcpy(s->cwd, "/");
    reply(s, "220 SOS2\r\n");
    return ERR_OK;
}

/* A failed session ends once no step runs and its file is closed. */
static void session_end(struct session *s) {
    (void)data_close(s, false);
    if (s->running) return;
    if (s->handle) {
        if (s->request != CLOSE_FILE) ask(s, CLOSE_FILE, 0);
        return;
    }
    network_client_end(&s->client);
    if (s->ring.data) {
        vm_cpu_free(s->ring.data, RING_PAGES);
        page_host_remote_changed();
    }
    memset(s, 0, sizeof(*s));
    --ftp.open;
}

const char *file_server_peer(unsigned slot) {
    if (slot >= SESSIONS) return 0;
    const struct session *s = &ftp.sessions[slot];
    return s->phase == READY && !s->client.failed ? ip4addr_ntoa(&s->peer) : 0;
}

void file_server_poll(bool addressed) {
    if (!ftp.ready) return;
    network_listen(&ftp.listener, addressed, FILE_SERVER_PORT, control_accepted, 0);
    for (unsigned i = 0; i < SESSIONS && ftp.open; ++i) {
        struct session *s = &ftp.sessions[i];
        if (s->phase == FREE) continue;
        if (!addressed) s->client.failed = true;
        else if (loop_time_us() >= s->deadline) {
            reply(s, "421 Timeout\r\n");
            s->client.failed = true;
        }
        if (!s->client.failed) {
            commands(s);
            transfer_step(s);
        }
        if (s->client.failed) session_end(s);
    }
}

unsigned file_server_held_pages(void) {
    unsigned pages = fs_space_held_pages(&ftp.files);
    for (unsigned i = 0; i < SESSIONS; ++i) pages += ftp.sessions[i].ring.data ? RING_PAGES : 0;
    return pages;
}

void file_server_init(void) {
    ftp.ready = fs_space_init(&ftp.files, 0, false, false);
}
