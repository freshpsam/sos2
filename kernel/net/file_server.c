#include "file_server.h"
#include "fs.h"
#include "network_server.h"
#include "page_host.h"
#include "platform.h"
#include "remote_desktop.h"
#include "vm.h"
#include "lwip/def.h"

/* The FTP server (file_server.h). CPU 0 runs the protocol in the network
 * poll and the I/O worker does the file work, a step at a time
 * (file_server_service), in a space of the server's own: fs_call without a
 * process. A session's ring carries a transfer's bytes between the two: the
 * worker fills it from a file and the poll sends them, or the poll fills it
 * from the data connection and the worker writes them. It holds TCP's whole
 * window, so the data connection never has bytes refused: lwIP offers those
 * again only four times a second.
 *
 * The worker yields inside file calls, and the poll runs meanwhile: each
 * side moves only its own end of the ring, and the poll leaves a session's
 * file, ring and request alone while a step runs. */
enum {
    SESSIONS = FILE_SERVER_SESSIONS,
    PATH_BYTES = USER_PATH_MAX + 1,
    /* The control connection's received bytes: lwIP may deliver many
     * segments at once (those that came after a lost one), and what has no
     * room waits (held) until the lines before it are taken. And its
     * longest line. */
    COMMAND_BYTES = 4096,
    LINE_MAX = 512,
    /* Commands wait while lwIP's send queue has less room than this, in
     * segments and bytes, so that the longest reply (MLST's) and a
     * transfer's last after it fit: one refused ends the session. */
    REPLY_SEGMENTS = 4,
    REPLY_BYTES = 512,
    RING_BYTES = TCP_WND,
    RING_PAGES = (RING_BYTES + PAGE_SIZE - 1) / PAGE_SIZE,
    /* A step reads, writes or lists at most this; a read waits for this
     * much room in the ring, a write for this many bytes or the upload's
     * end. */
    STEP_BYTES = 32768,
    STEP_LEAST = 16384,
    /* A listing's longest line: "-rw-r--r-- 1 sos2 sos2 ", the size,
     * " Jan  1  1970 ", a name and CRLF. */
    LIST_LINE_MAX = 23 + 10 + 14 + USER_PATH_MAX + 2,
    COMMANDS_PER_POLL = 8,
    LOGIN_US = 60000000,
    IDLE_US = 600000000,
    CONNECT_US = 30000000
};

_Static_assert(STEP_BYTES <= USER_FILE_IO_MAX && STEP_LEAST <= RING_BYTES,
               "a step is one file call");
_Static_assert(COMMAND_BYTES > LINE_MAX, "a whole line and its end fit");
_Static_assert(MEMP_NUM_TCP_PCB_LISTEN >= 3 + SESSIONS,
               "VNC, FTP, Telnet and one data listener per FTP session");

enum phase { FREE, USER, PASS, READY };
/* The data connection: none, listened for (PASV), to make (PORT), being
 * made, open. */
enum data { NO_DATA, LISTENING, ACTIVE, CONNECTING, OPEN };
enum transfer { NO_TRANSFER, RETRIEVE, LIST, NAMES, FACTS, STORE };
/* The worker's one-off steps. A transfer's reads and writes follow from its
 * state (step_wanted). */
enum request {
    NO_REQUEST, INFO, CHANGE_DIRECTORY, MAKE, REMOVE_FILE, REMOVE_DIRECTORY, RENAME,
    OPEN_FILE, CLOSE_FILE
};
enum step { NO_STEP, REQUEST, TRUNCATE, READ, WRITE };

struct session {
    struct tcp_pcb *control, *listener, *data;
    enum phase phase;
    bool failed;       /* lost, timed out, quit or closed: the poll ends it */
    bool closing;      /* the client's FIN: its lines are answered first */
    uint64_t deadline; /* the login's, then idleness's */
    ip4_addr_t peer;
    /* The control connection's received bytes, and the line to act on;
     * not told to TCP (tcp_recved) until taken. */
    uint8_t received[COMMAND_BYTES];
    unsigned head, count;
    struct pbuf *held; /* a delivery's bytes that received had no room for */
    bool overlong;     /* the rest of a line too long is passed over */
    bool line_ready;
    char line[LINE_MAX + 1];
    char cwd[PATH_BYTES], path[PATH_BYTES], from[PATH_BYTES];
    bool renaming, append;
    uint32_t restart, offset; /* REST's, and the transfer's place in its file */
    enum data data_state;
    uint16_t active_port; /* PORT's, at the client's own address */
    bool data_ended, data_lost; /* the client's FIN; a reset or failure */
    uint64_t data_deadline;
    enum transfer transfer;
    const char *ending; /* the transfer's last reply, once its file is closed */
    int32_t error;      /* a read's or write's failure */
    uint32_t handle;    /* the transfer's file or directory, until its end */
    bool truncate;      /* a STOR's file, emptied once its data comes */
    /* The transfer's bytes; written: taken from the ring and not yet told
     * to TCP (tcp_recved). */
    uint8_t *ring;
    unsigned ring_head, ring_count, written;
    enum request request;
    bool running, done;
    int32_t result;
    struct user_path_info info;
    void (*then)(struct session *);
};

static struct {
    bool ready;
    struct tcp_pcb *listener;
    unsigned open; /* the sessions not FREE */
    unsigned next; /* the session the worker looks at first */
    struct session sessions[SESSIONS];
    struct fs_space files;
} state __attribute__((section(".cpu_private")));

static u16_t data_port(const struct session *s) {
    return (u16_t)(FILE_SERVER_DATA_PORT + (s - state.sessions));
}

static void reply(struct session *s, const char *text) {
    if (s->failed || !s->control) return;
    if (tcp_write(s->control, text, (u16_t)strlen(text), TCP_WRITE_FLAG_COPY) != ERR_OK)
        s->failed = true;
    else (void)tcp_output(s->control);
}

/* Room in lwIP's send queue for replies (REPLY_SEGMENTS). */
static bool can_reply(const struct session *s) {
    return s->control && tcp_sndqueuelen(s->control) <= TCP_SND_QUEUELEN - REPLY_SEGMENTS &&
           tcp_sndbuf(s->control) >= REPLY_BYTES;
}

static bool same(const char *a, const char *b) { return !strcmp(a, b); }

static const char *base_name(const char *path) {
    const char *name = path;
    for (; *path; ++path)
        if (*path == '/' && path[1]) name = path + 1;
    return name;
}

/* name, absolute or from dir, as the canonical path fs.c takes: "." and ".."
 * followed, no empty part, no slash at its end. False when too long. */
static bool resolve(const char *dir, const char *name, char out[PATH_BYTES]) {
    size_t length = 0;
    if (name[0] != '/' && !same(dir, "/")) {
        length = strlen(dir);
        memcpy(out, dir, length);
    }
    for (const char *part = name; *part;) {
        while (*part == '/') ++part;
        size_t n = 0;
        while (part[n] && part[n] != '/') ++n;
        if (!n) break;
        if (n == 2 && part[0] == '.' && part[1] == '.') {
            while (length && out[length - 1] != '/') --length;
            if (length) --length;
        } else if (n != 1 || part[0] != '.') {
            if (length + 1 + n > USER_PATH_MAX) return false;
            out[length++] = '/';
            memcpy(out + length, part, n);
            length += n;
        }
        part += n;
    }
    if (!length) out[length++] = '/';
    out[length] = 0;
    return true;
}

/* An entry of dir that may change: on a volume, or at the root a volume
 * itself. */
static bool changes(const char *dir, const char *name) {
    char path[PATH_BYTES];
    return resolve(dir, name, path) && fs_volume_path(path);
}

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

/* MLSD's and MLST's facts, and the space before the name. */
static char *facts(char *out, bool directory, uint32_t size) {
    if (directory) return stpcpy(out, "type=dir; ");
    return stpcpy(decimal(stpcpy(out, "type=file;size="), size), "; ");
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

/* The ring. */

static unsigned ring_room(const struct session *s) { return RING_BYTES - s->ring_count; }

/* The bytes at the head up to the ring's end. */
static unsigned ring_run(const struct session *s) {
    unsigned length = RING_BYTES - s->ring_head;
    return length < s->ring_count ? length : s->ring_count;
}

static void ring_take(struct session *s, unsigned length) {
    s->ring_head = (s->ring_head + length) % RING_BYTES;
    s->ring_count -= length;
}

static void ring_put(struct session *s, const void *bytes, unsigned length) {
    unsigned tail = (s->ring_head + s->ring_count) % RING_BYTES, first = RING_BYTES - tail;
    if (first > length) first = length;
    memcpy(s->ring + tail, bytes, first);
    memcpy(s->ring, (const uint8_t *)bytes + first, length - first);
    s->ring_count += length;
}

/* Bytes taken from the data connection, told to TCP, which opens its window
 * as far again. */
static void acknowledge(struct session *s, unsigned length) {
    for (; length && s->data; length -= length > 0xffff ? 0xffff : length)
        tcp_recved(s->data, (u16_t)(length > 0xffff ? 0xffff : length));
}

/* The ring emptied, its bytes told to TCP as taken. */
static void ring_clear(struct session *s) {
    acknowledge(s, s->ring_count + s->written);
    s->ring_head = s->ring_count = s->written = 0;
}

/* The worker's steps. */

static user_ptr pointer(const void *p) { return (user_ptr)(uintptr_t)p; }

static int32_t file_call(uint32_t call, user_ptr a, user_ptr b, user_ptr c, user_ptr d) {
    return fs_call(&state.files, 0, call, a, b, c, d);
}

static int32_t path_call(uint32_t call, const char *path, user_ptr c, user_ptr d) {
    return file_call(call, pointer(path), strlen(path), c, d);
}

static int32_t close_file(struct session *s) {
    int32_t result = file_call(SYS_FILE_CLOSE, s->handle, 0, 0, 0);
    s->handle = 0;
    return result;
}

/* A listing's line for an entry, its length: ls -l's (no times are kept),
 * MLSD's facts or the name alone. */
static unsigned list_entry(struct session *s, const struct user_file_entry *entry, bool changes) {
    char line[LIST_LINE_MAX + 1], *out = line;
    bool directory = entry->type == USER_PATH_DIRECTORY;
    if (s->transfer == FACTS) out = facts(out, directory, entry->size);
    else if (s->transfer == LIST) {
        out = stpcpy(out, directory ? changes ? "drwxr-xr-x" : "dr-xr-xr-x"
                          : changes ? "-rw-r--r--"
                                    : "-r--r--r--");
        out = stpcpy(out, " 1 sos2 sos2 ");
        char size[12];
        unsigned digits = (unsigned)(decimal(size, entry->size) - size);
        for (; digits < 10; ++digits) *out++ = ' ';
        out = stpcpy(stpcpy(out, size), " Jan  1  1970 ");
    }
    out = stpcpy(stpcpy(out, entry->name), "\r\n");
    ring_put(s, line, (unsigned)(out - line));
    return (unsigned)(out - line);
}

static int32_t open_transfer(struct session *s) {
    int32_t handle, result = 0;
    if (s->transfer == STORE) {
        /* Its file is emptied once the upload's data comes (step_wanted):
         * one whose data connection fails leaves the file as it was. */
        unsigned flags = USER_FILE_WRITE;
        if (!s->offset || s->append) flags |= USER_FILE_CREATE;
        handle = path_call(SYS_FILE_OPEN, s->path, flags, 0);
        if (handle < 0) return handle;
        s->handle = (uint32_t)handle;
        s->truncate = !s->append && !s->offset;
        if (s->offset && !s->append) {
            /* REST: a resumed upload goes on from at most the file's end. */
            int32_t size = file_call(SYS_FILE_SIZE, s->handle, 0, 0, 0);
            result = size < 0 ? size : (uint32_t)size < s->offset ? USER_EINVAL : 0;
        }
    } else if (s->transfer == RETRIEVE) {
        /* REST: a download from past the file's end sends nothing. */
        if ((handle = path_call(SYS_FILE_OPEN, s->path, USER_FILE_READ, 0)) < 0) return handle;
        s->handle = (uint32_t)handle;
    } else {
        /* A listing: a directory's entries, or a file's own line. */
        handle = path_call(SYS_FILE_OPEN, s->path, USER_FILE_READ | USER_FILE_DIRECTORY, 0);
        if (handle >= 0) s->handle = (uint32_t)handle;
        if (handle != USER_ENOTDIR || s->transfer == FACTS) return handle < 0 ? handle : 0;
        if ((result = path_call(SYS_PATH_INFO, s->path, pointer(&s->info), 0))) return result;
        struct user_file_entry entry = {USER_PATH_FILE, s->info.size, {0}};
        strcpy(entry.name, base_name(s->path));
        (void)list_entry(s, &entry, fs_volume_path(s->path));
        return 0;
    }
    if (result < 0) (void)close_file(s);
    return result < 0 ? result : 0;
}

/* Apply working directory changes in file operation order, even when a
 * session's reply has to wait. Follow renamed ancestors in every session.
 * On removal, step up to the parent. */
static void directory_changed(const char *from, const char *to) {
    size_t n = strlen(from);
    for (unsigned i = 0; i < SESSIONS; ++i) {
        struct session *s = &state.sessions[i];
        char *cwd = s->cwd;
        if (s->phase != READY || strlen(cwd) < n || memcmp(cwd, from, n) ||
            (cwd[n] && cwd[n] != '/')) continue;
        if (!to) {
            (void)resolve(from, "..", cwd);
            continue;
        }
        size_t length = strlen(to), suffix = strlen(cwd + n);
        if (length + suffix > USER_PATH_MAX) suffix = 0;
        memmove(cwd + length, cwd + n, suffix);
        memcpy(cwd, to, length);
        cwd[length + suffix] = 0;
    }
}

static int32_t request(struct session *s) {
    switch (s->request) {
        case INFO: return path_call(SYS_PATH_INFO, s->path, pointer(&s->info), 0);
        case CHANGE_DIRECTORY: {
            int32_t result = path_call(SYS_PATH_INFO, s->path, pointer(&s->info), 0);
            if (result) return result;
            if (s->info.type != USER_PATH_DIRECTORY) return USER_ENOTDIR;
            strcpy(s->cwd, s->path);
            return 0;
        }
        case MAKE: return path_call(SYS_PATH_MKDIR, s->path, 0, 0);
        case REMOVE_FILE:
        case REMOVE_DIRECTORY: {
            /* Each removes only its own kind: littlefs removes both. */
            int32_t result = path_call(SYS_PATH_INFO, s->path, pointer(&s->info), 0);
            if (result) return result;
            if (s->request == REMOVE_FILE && s->info.type == USER_PATH_DIRECTORY)
                return USER_EISDIR;
            if (s->request == REMOVE_DIRECTORY && s->info.type != USER_PATH_DIRECTORY)
                return USER_ENOTDIR;
            result = path_call(SYS_PATH_REMOVE, s->path, 0, 0);
            if (!result && s->request == REMOVE_DIRECTORY) directory_changed(s->path, 0);
            return result;
        }
        case RENAME: {
            int32_t result = path_call(SYS_PATH_RENAME, s->from, pointer(s->path), strlen(s->path));
            if (!result) directory_changed(s->from, s->path);
            return result;
        }
        case OPEN_FILE: return open_transfer(s);
        case CLOSE_FILE: return close_file(s);
        default: return USER_EINVAL;
    }
}

/* The file's next bytes, or the directory's next lines, into the ring; at
 * the end its file is closed. */
static void read_step(struct session *s) {
    if (s->transfer == RETRIEVE) {
        unsigned tail = (s->ring_head + s->ring_count) % RING_BYTES, length = RING_BYTES - tail;
        if (length > ring_room(s)) length = ring_room(s);
        if (length > STEP_BYTES) length = STEP_BYTES;
        int32_t count =
            file_call(SYS_FILE_READ, s->handle, pointer(s->ring + tail), length, s->offset);
        if (count < 0) s->error = count;
        else if (count) {
            s->ring_count += (unsigned)count;
            s->offset += (unsigned)count;
        } else (void)close_file(s);
        return;
    }
    for (unsigned added = 0; added < STEP_BYTES && ring_room(s) >= LIST_LINE_MAX;) {
        struct user_file_entry entry;
        int32_t result = file_call(SYS_FILE_NEXT, s->handle, pointer(&entry), 0, 0);
        if (result <= 0) {
            if (result < 0) s->error = result;
            else (void)close_file(s);
            return;
        }
        added += list_entry(s, &entry, changes(s->path, entry.name));
    }
}

/* The ring's next bytes into the file. */
static void write_step(struct session *s) {
    unsigned length = ring_run(s);
    if (length > STEP_BYTES) length = STEP_BYTES;
    int32_t count = file_call(SYS_FILE_WRITE, s->handle, pointer(s->ring + s->ring_head), length,
                              s->append ? USER_FILE_END : s->offset);
    if (count <= 0) {
        s->error = count < 0 ? count : USER_ENOSPC;
        return;
    }
    s->offset += (unsigned)count;
    ring_take(s, (unsigned)count);
    s->written += (unsigned)count;
}

/* An upload's file emptied, as its STOR asks, before its first bytes. */
static void truncate_step(struct session *s) {
    int32_t result = file_call(SYS_FILE_TRUNCATE, s->handle, 0, 0, 0);
    if (result < 0) s->error = result;
    s->truncate = false;
}

static enum step step_wanted(const struct session *s) {
    if (s->phase == FREE || s->running) return NO_STEP;
    if (s->request) return s->done ? NO_STEP : REQUEST;
    if (!s->handle || s->error || s->ending) return NO_STEP;
    if (s->transfer == STORE && s->truncate) {
        /* Once the data connection has brought bytes, or its end. */
        bool begun = s->data_state == OPEN && !s->data_lost && (s->ring_count || s->data_ended);
        return begun ? TRUNCATE : NO_STEP;
    }
    if (s->transfer == STORE)
        return s->ring_count && (s->ring_count >= STEP_LEAST || s->data_ended) ? WRITE : NO_STEP;
    return ring_room(s) >= STEP_LEAST ? READ : NO_STEP;
}

bool file_server_pending(void) {
    for (unsigned i = 0; i < SESSIONS && state.open; ++i)
        if (step_wanted(&state.sessions[i])) return true;
    return false;
}

void file_server_service(void) {
    for (unsigned n = 0; n < SESSIONS; ++n) {
        struct session *s = &state.sessions[state.next];
        state.next = (state.next + 1) % SESSIONS;
        enum step step = step_wanted(s);
        if (!step) continue;
        s->running = true;
        if (step == REQUEST) {
            s->result = request(s);
            s->done = true;
        } else if (step == TRUNCATE) truncate_step(s);
        else if (step == READ) read_step(s);
        else write_step(s);
        s->running = false;
        return;
    }
}

static void ask(struct session *s, enum request request, void (*then)(struct session *)) {
    s->request = request;
    s->done = false;
    s->then = then;
}

/* The data connection. */

static err_t data_received(void *argument, struct tcp_pcb *pcb, struct pbuf *p, err_t error) {
    struct session *s = argument;
    if (!p || error != ERR_OK) { /* the client's FIN */
        if (p) pbuf_free(p);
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
    if (!s->ring || p->tot_len > ring_room(s)) return ERR_MEM;
    network_ring_put(s->ring, RING_BYTES, s->ring_head, s->ring_count, p);
    s->ring_count += p->tot_len;
    pbuf_free(p);
    return ERR_OK;
}

static void data_failed(void *argument, err_t error) {
    (void)error;
    struct session *s = argument;
    s->data = 0; /* lwIP has freed it */
    s->data_lost = true;
}

static err_t data_connected(void *argument, struct tcp_pcb *pcb, err_t error) {
    (void)pcb;
    struct session *s = argument;
    if (error == ERR_OK) s->data_state = OPEN;
    return ERR_OK;
}

static void data_attach(struct session *s, struct tcp_pcb *pcb, enum data data_state) {
    s->data = pcb;
    s->data_state = data_state;
    tcp_arg(pcb, s);
    tcp_recv(pcb, data_received);
    tcp_err(pcb, data_failed);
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
        network_detach(s->data);
        if (!graceful) tcp_abort(s->data);
        else {
            acknowledge(s, s->written);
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
    struct tcp_pcb *pcb = tcp_new_ip_type(IPADDR_TYPE_V4);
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
        acknowledge(s, s->written);
        s->written = 0;
        /* An empty upload empties its file too. */
        if (s->data_ended && !s->ring_count && !s->running && !s->truncate)
            transfer_end(s, "226 Transfer complete\r\n", true);
        return;
    }
    /* What the client sent ahead stays out of what is sent. */
    while (s->ring_count) {
        int sent = network_send(s->data, s->ring + s->ring_head, ring_run(s));
        if (sent < 0) {
            transfer_end(s, "426 Connection failed; transfer aborted\r\n", false);
            return;
        }
        if (!sent) break;
        ring_take(s, (unsigned)sent);
        s->deadline = loop_time_us() + IDLE_US;
    }
    if (!s->ring_count && !s->handle) transfer_end(s, "226 Transfer complete\r\n", true);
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
    else if (!resolve(s->cwd, argument, s->path)) reply(s, error_text(USER_ENAMETOOLONG));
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

static void cwd_done(struct session *s) {
    reply(s, s->result ? error_text(s->result) : "250 Directory changed\r\n");
}

static void size_done(struct session *s) {
    char text[32];
    if (!s->result && s->info.type == USER_PATH_DIRECTORY) s->result = USER_EISDIR;
    if (s->result) reply(s, error_text(s->result));
    else {
        strcpy(decimal(stpcpy(text, "213 "), s->info.size), "\r\n");
        reply(s, text);
    }
}

static void facts_done(struct session *s) {
    char text[64 + 2 * PATH_BYTES], *out = text;
    if (s->result) {
        reply(s, error_text(s->result));
        return;
    }
    out = stpcpy(stpcpy(stpcpy(out, "250-Listing "), s->path), "\r\n ");
    out = facts(out, s->info.type == USER_PATH_DIRECTORY, s->info.size);
    stpcpy(stpcpy(out, s->path), "\r\n250 End\r\n");
    reply(s, text);
}

static void rename_from_done(struct session *s) {
    if (s->result) {
        reply(s, error_text(s->result));
        return;
    }
    strcpy(s->from, s->path);
    s->renaming = true;
    reply(s, "350 Ready for RNTO\r\n");
}

static void made_done(struct session *s) {
    char text[32 + 2 * PATH_BYTES];
    if (s->result) reply(s, error_text(s->result));
    else {
        stpcpy(quoted(stpcpy(text, "257 "), s->path), " created\r\n");
        reply(s, text);
    }
}

static void changed_done(struct session *s) {
    reply(s, s->result ? error_text(s->result) : "250 Done\r\n");
}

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
    unsigned port = data_port(s);
    if (extended) out = decimal(stpcpy(text, "229 Entering Extended Passive Mode (|||"), port);
    else {
        const ip4_addr_t *local = ip_2_ip4(&s->control->local_ip);
        out = stpcpy(text, "227 Entering Passive Mode (");
        for (unsigned i = 0; i < 4; ++i) out = stpcpy(decimal(out, ip4_addr_get_byte(local, i)), ",");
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
        s->failed = true;
    } else if (same(verb, "NOOP")) reply(s, "200 OK\r\n");
    else if (same(verb, "SYST")) reply(s, "215 UNIX Type: L8\r\n");
    else if (same(verb, "FEAT")) reply(s, features);
    else if (same(verb, "HELP"))
        reply(s, "214 ABOR APPE CDUP CWD DELE EPRT EPSV FEAT LIST MKD MLSD MLST NLST NOOP OPTS "
                 "PASS PASV PORT PWD QUIT REST RETR RMD RNFR RNTO SIZE STAT STOR SYST TYPE USER\r\n");
    else if (same(verb, "OPTS"))
        reply(s, !lwip_strnicmp(argument, "utf8", 4)   ? "200 Always in UTF8 mode\r\n"
                 : !lwip_strnicmp(argument, "mlst", 4) ? "200 MLST OPTS type;size;\r\n"
                                                       : "501 Option not understood\r\n");
    else if (same(verb, "AUTH") || same(verb, "PBSZ") || same(verb, "PROT"))
        reply(s, "502 No TLS\r\n");
    else if (same(verb, "USER")) {
        if (s->phase == READY) reply(s, "503 Already logged in\r\n");
        else {
            s->phase = PASS;
            reply(s, "331 Password required\r\n");
        }
    } else if (same(verb, "PASS")) {
        if (s->phase != PASS) reply(s, s->phase == READY ? "503 Already logged in\r\n"
                                                         : "503 Login with USER first\r\n");
        else if (!remote_desktop_password_right(argument)) {
            s->phase = USER;
            reply(s, "530 Login incorrect\r\n");
        } else if (!(s->ring = vm_cpu_alloc(RING_PAGES))) {
            reply(s, "421 Out of memory\r\n");
            s->failed = true;
        } else {
            s->phase = READY;
            page_host_remote_changed();
            s->deadline = loop_time_us() + IDLE_US;
            reply(s, "230 Logged in\r\n");
        }
    } else if (s->phase != READY) reply(s, "530 Please log in with USER and PASS\r\n");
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

/* As many of the held bytes as received has room for. */
static void take_held(struct session *s) {
    if (!s->held || s->count == COMMAND_BYTES) return;
    unsigned length = network_ring_put(s->received, COMMAND_BYTES, s->head, s->count, s->held);
    s->count += length;
    if (length < s->held->tot_len) s->held = pbuf_free_header(s->held, (u16_t)length);
    else {
        pbuf_free(s->held);
        s->held = 0;
    }
}

/* Bytes taken, told to TCP, and held ones moved into their room. */
static void consume(struct session *s, unsigned length) {
    s->head = (s->head + length) % COMMAND_BYTES;
    s->count -= length;
    if (s->control) tcp_recved(s->control, (u16_t)length);
    take_held(s);
}

/* The next whole line into s->line, Telnet's commands (IAC and the byte
 * after it, as clients send them before ABOR) and its CR left out. A line
 * passed over is answered, so each waits for room (can_reply). */
static bool next_line(struct session *s) {
    while (can_reply(s)) {
        unsigned end = 0;
        while (end < s->count && s->received[(s->head + end) % COMMAND_BYTES] != '\n') ++end;
        if (end == s->count) {
            if (s->count < LINE_MAX) return false;
            if (!s->overlong) reply(s, "500 Line too long\r\n");
            s->overlong = true;
            consume(s, s->count);
            continue;
        }
        if (s->overlong || end > LINE_MAX) {
            if (!s->overlong) reply(s, "500 Line too long\r\n");
            s->overlong = false;
            consume(s, end + 1);
            continue;
        }
        unsigned length = 0;
        for (unsigned i = 0; i < end; ++i) {
            uint8_t byte = s->received[(s->head + i) % COMMAND_BYTES];
            if (byte == 255 && i + 1 < end) {
                byte = s->received[(s->head + ++i) % COMMAND_BYTES];
                if (byte != 255) continue; /* IAC IAC is the byte 255 */
            }
            s->line[length++] = (char)byte;
        }
        if (length && s->line[length - 1] == '\r') --length;
        s->line[length] = 0;
        consume(s, end + 1);
        /* A NUL would cut a name short. */
        if (strlen(s->line) != length) {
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
    for (unsigned n = 0; n < COMMANDS_PER_POLL && !s->failed && can_reply(s); ++n) {
        if (s->request) {
            if (!s->done) return;
            s->request = NO_REQUEST;
            s->then(s);
            continue;
        }
        if (!s->line_ready && !next_line(s)) {
            /* After the client's FIN, the session ends once its last line
             * is answered (can_reply: none waits for room) and no transfer
             * runs. */
            if (s->closing && !s->transfer && can_reply(s)) s->failed = true;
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
        /* After a wrong password the next waits its turn. */
        if (same(verb, "PASS") && s->phase == PASS && remote_desktop_refusing()) return;
        s->line_ready = false;
        if (s->phase == READY) s->deadline = loop_time_us() + IDLE_US;
        if (!length || (s->line[length] && s->line[length] != ' '))
            reply(s, "500 Unknown command\r\n");
        else execute(s, verb, argument);
    }
}

/* Sessions. */

static err_t control_received(void *argument, struct tcp_pcb *pcb, struct pbuf *p, err_t error) {
    (void)pcb;
    struct session *s = argument;
    if (error != ERR_OK) {
        if (p) pbuf_free(p);
        s->failed = true;
        return ERR_OK;
    }
    if (!p) { /* the client's FIN */
        s->closing = true;
        return ERR_OK;
    }
    /* What received has no room for is held, taken as lines before it are;
     * while some is, lwIP keeps the next delivery and offers it again. */
    if (s->held) return ERR_MEM;
    s->held = p;
    take_held(s);
    return ERR_OK;
}

static void control_lost(void *argument, err_t error) {
    (void)error;
    struct session *s = argument;
    s->control = 0; /* lwIP has freed it */
    s->failed = true;
}

/* Take a control connection while a session is free. Its peer also owns
 * the session's active and passive data connections. */
static err_t control_accepted(void *argument, struct tcp_pcb *pcb, err_t error) {
    (void)argument;
    if (error != ERR_OK || !pcb) return ERR_VAL;
    struct session *s = 0;
    for (unsigned i = 0; i < SESSIONS && !s; ++i)
        if (state.sessions[i].phase == FREE) s = &state.sessions[i];
    if (!remote_desktop_password()[0] || !s) return ERR_MEM;
    network_configure_client(pcb);
    memset(s, 0, sizeof(*s));
    ++state.open;
    s->control = pcb;
    s->phase = USER;
    s->deadline = loop_time_us() + LOGIN_US;
    ip4_addr_copy(s->peer, *ip_2_ip4(&pcb->remote_ip));
    strcpy(s->cwd, "/");
    tcp_arg(pcb, s);
    tcp_recv(pcb, control_received);
    tcp_err(pcb, control_lost);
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
    if (s->control) {
        /* Unread bytes would make the close a reset, which may beat the
         * last reply. */
        if (s->count) tcp_recved(s->control, (u16_t)s->count);
        if (s->held) tcp_recved(s->control, s->held->tot_len);
        network_close(s->control);
    }
    if (s->held) pbuf_free(s->held);
    if (s->ring) {
        vm_cpu_free(s->ring, RING_PAGES);
        page_host_remote_changed();
    }
    memset(s, 0, sizeof(*s));
    --state.open;
}

const char *file_server_peer(unsigned slot) {
    if (slot >= SESSIONS) return 0;
    const struct session *s = &state.sessions[slot];
    return s->phase == READY && !s->failed ? ip4addr_ntoa(&s->peer) : 0;
}

void file_server_disconnect(void) {
    for (unsigned i = 0; i < SESSIONS; ++i)
        if (state.sessions[i].phase != FREE) state.sessions[i].failed = true;
}

void file_server_poll(bool addressed) {
    if (!state.ready) return;
    bool enabled = addressed && remote_desktop_password()[0];
    network_listen(&state.listener, enabled, FILE_SERVER_PORT, control_accepted, 0);
    for (unsigned i = 0; i < SESSIONS && state.open; ++i) {
        struct session *s = &state.sessions[i];
        if (s->phase == FREE) continue;
        if (!enabled) s->failed = true;
        else if (loop_time_us() >= s->deadline) {
            reply(s, "421 Timeout\r\n");
            s->failed = true;
        }
        if (!s->failed) {
            commands(s);
            transfer_step(s);
        }
        if (s->failed) session_end(s);
    }
}

unsigned file_server_held_pages(void) {
    unsigned pages = fs_space_held_pages(&state.files);
    for (unsigned i = 0; i < SESSIONS; ++i) pages += state.sessions[i].ring ? RING_PAGES : 0;
    return pages;
}

void file_server_init(void) {
    memset(&state, 0, sizeof(state));
    state.ready = fs_space_init(&state.files, 0, false);
}
