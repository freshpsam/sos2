#ifndef SOS2_FTP_H
#define SOS2_FTP_H
#include "file_server.h"
#include "server.h"
#include "storage/fs.h"

/* The FTP server (file_server.h). CPU 0 runs the protocol in the network
 * poll (file_server.c) and the I/O worker does the file work, a step at a
 * time (ftp_files.c), in a space of the server's own: fs_call without a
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
    /* The control connection's received bytes, and its longest line. */
    COMMAND_BYTES = 4096,
    LINE_MAX = 512,
    RING_BYTES = TCP_WND
};

enum phase { FREE, USER, READY };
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

struct session {
    struct network_client client; /* the control connection */
    struct tcp_pcb *listener, *data;
    enum phase phase;
    uint64_t deadline; /* the login's, then idleness's */
    ip4_addr_t peer;
    uint8_t received[COMMAND_BYTES];
    bool overlong; /* the rest of a line too long is passed over */
    bool line_ready;
    char line[LINE_MAX + 1]; /* to act on */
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
    struct ring ring;
    unsigned written;
    enum request request;
    bool running, done;
    int32_t result;
    struct user_path_info info;
    void (*then)(struct session *);
};

extern struct ftp {
    bool ready;
    struct tcp_pcb *listener;
    unsigned open; /* the sessions not FREE */
    unsigned next; /* the session the worker looks at first */
    struct session sessions[SESSIONS];
    struct fs_space files;
} ftp;

static inline unsigned ring_room(const struct session *s) { return RING_BYTES - s->ring.count; }

/* ftp_files.c, whose steps file_server_service takes. */

/* name, absolute or from dir, as the canonical path fs.c takes: "." and ".."
 * followed, no empty part, no slash at its end. False when too long. */
bool ftp_resolve(const char *dir, const char *name, char out[PATH_BYTES]);
/* MLSD's and MLST's facts, and the space before the name. */
char *ftp_facts(char *out, bool directory, uint32_t size);
#endif
