#include "ftp.h"
#include "platform.h"

/* The FTP server's file work (ftp.h): what the I/O worker does. */
enum {
    /* A step reads, writes or lists at most this; a read waits for this
     * much room in the ring, a write for this many bytes or the upload's
     * end. */
    STEP_BYTES = 32768,
    STEP_LEAST = 16384,
    /* A listing's longest line: "-rw-r--r-- 1 sos2 sos2 ", the size,
     * " Jan  1  1970 ", a name and CRLF. */
    LIST_LINE_MAX = 23 + 10 + 14 + USER_PATH_MAX + 2
};

_Static_assert(STEP_BYTES <= USER_FILE_IO_MAX && STEP_LEAST <= (int)RING_BYTES,
               "a step is one file call");

enum step { NO_STEP, REQUEST, TRUNCATE, READ, WRITE };

static const char *base_name(const char *path) {
    const char *name = path;
    for (; *path; ++path)
        if (*path == '/' && path[1]) name = path + 1;
    return name;
}

bool ftp_resolve(const char *dir, const char *name, char out[PATH_BYTES]) {
    size_t length = 0;
    if (name[0] != '/' && strcmp(dir, "/")) {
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
    return ftp_resolve(dir, name, path) && fs_volume_path(path);
}

char *ftp_facts(char *out, bool directory, uint32_t size) {
    if (directory) return stpcpy(out, "type=dir; ");
    return stpcpy(decimal(stpcpy(out, "type=file;size="), size), "; ");
}

static user_ptr pointer(const void *p) { return (user_ptr)(uintptr_t)p; }

static int32_t file_call(uint32_t call, user_ptr a, user_ptr b, user_ptr c, user_ptr d) {
    return fs_call(&ftp.files, 0, call, a, b, c, d);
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
    if (s->transfer == FACTS) out = ftp_facts(out, directory, entry->size);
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
    ring_put(&s->ring, line, (unsigned)(out - line));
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
        struct session *s = &ftp.sessions[i];
        char *cwd = s->cwd;
        if (s->phase != READY || strlen(cwd) < n || memcmp(cwd, from, n) ||
            (cwd[n] && cwd[n] != '/')) continue;
        if (!to) {
            (void)ftp_resolve(from, "..", cwd);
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
        unsigned tail = (s->ring.head + s->ring.count) % RING_BYTES, length = RING_BYTES - tail;
        if (length > ring_room(s)) length = ring_room(s);
        if (length > STEP_BYTES) length = STEP_BYTES;
        int32_t count =
            file_call(SYS_FILE_READ, s->handle, pointer(s->ring.data + tail), length, s->offset);
        if (count < 0) s->error = count;
        else if (count) {
            s->ring.count += (unsigned)count;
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
    unsigned length = ring_run(&s->ring);
    if (length > STEP_BYTES) length = STEP_BYTES;
    int32_t count = file_call(SYS_FILE_WRITE, s->handle, pointer(s->ring.data + s->ring.head),
                              length, s->append ? USER_FILE_END : s->offset);
    if (count <= 0) {
        s->error = count < 0 ? count : USER_ENOSPC;
        return;
    }
    s->offset += (unsigned)count;
    ring_drop(&s->ring, (unsigned)count);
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
        bool begun = s->data_state == OPEN && !s->data_lost && (s->ring.count || s->data_ended);
        return begun ? TRUNCATE : NO_STEP;
    }
    if (s->transfer == STORE)
        return s->ring.count && (s->ring.count >= STEP_LEAST || s->data_ended) ? WRITE : NO_STEP;
    return ring_room(s) >= STEP_LEAST ? READ : NO_STEP;
}

bool file_server_pending(void) {
    for (unsigned i = 0; i < SESSIONS && ftp.open; ++i)
        if (step_wanted(&ftp.sessions[i])) return true;
    return false;
}

void file_server_service(void) {
    for (unsigned n = 0; n < SESSIONS; ++n) {
        struct session *s = &ftp.sessions[ftp.next];
        ftp.next = (ftp.next + 1) % SESSIONS;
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
