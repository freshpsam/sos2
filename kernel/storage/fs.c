#include "fs.h"
#include "ramfs.h"
#include "volumes.h"
#include "boot/runtime_files.h"
#include "desktop/apps.h"
#include "memory/page_alloc.h"

enum {
    INTERNAL_PATH = USER_PATH_MAX + FS_ROOT_MAX,
    RESOURCE = 1,
    RESOURCE_DIR = 2,
    DISK_FILE = 3,
    DISK_DIR = 4
};

/* An open file, which a process's handles for it share. A lost one was removed,
 * replaced or could not be reopened after a rename: its littlefs file is
 * closed, its path empty, and every operation except close fails. Its cache is
 * a page of its own while it is open: a process's 64 would take 256 KiB. On
 * the temporary volume an inode holds a ramfs node instead, one for each node
 * a process has open; such an inode is never lost and keeps no path. */
struct inode {
    struct volume *volume;
    unsigned refs, node;
    bool lost;
    char path[INTERNAL_PATH];
    lfs_file_t file;
    struct lfs_file_config config;
    unsigned char *cache;
};

_Static_assert(CACHE == PAGE_SIZE, "an inode's cache is a page");
_Static_assert(LFS_TYPE_REG == USER_PATH_FILE && LFS_TYPE_DIR == USER_PATH_DIRECTORY,
               "littlefs's types are the ABI's");

/* The open directory of the handle with its index. */
struct directory {
    struct volume *volume;
    lfs_dir_t dir;
    /* On the temporary volume: its node, and how far a listing got. */
    unsigned node;
    uint64_t position;
    bool lost;
    char path[INTERNAL_PATH];
};

/* Open-file tables belong to each process, even when pages share the browser
 * profile: a fixed global table would let a few pages exhaust it for all. */
struct fs_pool {
    struct inode inodes[USER_FILE_HANDLE_MAX];
    struct directory directories[USER_FILE_HANDLE_MAX];
    struct fs_pool *next; /* Every live process's tables, for path changes. */
};
static struct fs_pool *pools;

/* CPU-only buffers are cached: every file read and write copies through them. */
static unsigned char *transfer;

void fs_init(const struct platform_devices *devices) {
    transfer = vm_cpu_alloc(PAGES(USER_FILE_IO_MAX));
    if (!transfer) panic("not enough memory for temporary storage");
    volumes_init(devices);
}

static bool full_view(const struct fs_space *s) {
    return s->view == FS_SHELL || s->view == FS_SERVER;
}

bool fs_space_init(struct fs_space *s, const char *name, bool app, bool testing) {
    *s = (struct fs_space){0};
    if (!name) s->view = FS_SERVER;
    else if (!app && !strcmp(name, "shell")) s->view = FS_SHELL;
    else if (!app && !strcmp(name, "browser")) s->view = FS_BROWSER;
    else if (!app && !strcmp(name, "update")) s->view = FS_UPDATE;
    if (name && !app_id_valid(name)) return false;
    /* fs_space_close releases the tables, including after a failed start. */
    struct fs_pool *pool = vm_cpu_alloc(PAGES(sizeof(*pool)));
    if (!pool) return false;
    s->pool = pool;
    pool->next = pools;
    pools = pool;
    if (!name || s->view == FS_UPDATE) return true;
    if (testing) {
        s->scratch = ramfs_private_root();
        if (!s->scratch) return false;
    } else if (app) strcpy(stpcpy(stpcpy(s->data, "/apps/"), name), "/data");
    else if (!full_view(s)) strcpy(stpcpy(s->data, "/data/"), name);
    if (s->data[0] && volumes[DATA].mounted) (void)lfs_mkdir(&volumes[DATA].fs, s->data);
    s->tmp = ramfs_private_root();
    return s->tmp != 0;
}

/* A process's open file at a path of the data volume, or 0. */
static struct inode *open_inode(struct fs_pool *pool, struct volume *v, const char *relative) {
    for (unsigned i = 0; i < USER_FILE_HANDLE_MAX; ++i)
        if (pool->inodes[i].volume == v && !strcmp(pool->inodes[i].path, relative))
            return &pool->inodes[i];
    return 0;
}

static void lose(struct inode *n) {
    n->lost = true;
    n->path[0] = 0;
}

/* A removed or replaced file: littlefs gives its blocks back to the
 * allocator unless a handle has unsynced writes, so no handle, in any
 * process, may read them again. Each becomes lost (EIO), its name forgotten,
 * so the next open finds the file now at that path. */
static void forget_file(struct volume *v, const char *relative) {
    for (struct fs_pool *p = pools; p; p = p->next) {
        struct inode *n = open_inode(p, v, relative);
        if (n) {
            lfs_file_close(&v->fs, &n->file);
            lose(n);
        }
        for (unsigned i = 0; i < USER_FILE_HANDLE_MAX; ++i) {
            struct directory *d = &p->directories[i];
            if (d->volume != v || strcmp(d->path, relative)) continue;
            lfs_dir_close(&v->fs, &d->dir);
            d->lost = true;
            d->path[0] = 0;
        }
    }
}

static int remove_entry(struct volume *v, const char *path) {
    int err = lfs_remove(&v->fs, path);
    if (!err) forget_file(v, path);
    return err;
}

/* Commits what the file holds unwritten. A clean file is left alone: littlefs's
 * sync would clear its stale (dusty) mark, which keeps the old blocks it still
 * reads out of the allocator until the lock reopens it. */
static int sync_inode(struct inode *n) {
    return n->file.flags & (LFS_F_DIRTY | LFS_F_WRITING) ? lfs_file_sync(&n->volume->fs, &n->file)
                                                         : 0;
}

static int close_handle(struct fs_handle *h) {
    int result = 0;
    if (h->kind == DISK_FILE && in_ram(((struct inode *)h->object)->volume)) {
        struct inode *n = h->object;
        if (!--n->refs) {
            ramfs_release(n->node);
            *n = (struct inode){0};
        }
    } else if (h->kind == DISK_FILE) {
        struct inode *n = h->object;
        /* A lost inode's littlefs file is already closed. */
        result = n->lost ? USER_EIO : sync_inode(n);
        if (!n->lost && (h->flags & USER_FILE_WRITE)) app_changed(n->path);
        if (!--n->refs) {
            int closed = n->lost ? 0 : lfs_file_close(&n->volume->fs, &n->file);
            if (!result) result = closed;
            vm_cpu_free(n->cache, 1);
            *n = (struct inode){0};
        }
    } else if (h->kind == DISK_DIR) {
        struct directory *dir = h->object;
        if (in_ram(dir->volume)) ramfs_release(dir->node);
        else if (!dir->lost) result = lfs_dir_close(&dir->volume->fs, &dir->dir);
        *dir = (struct directory){0};
    }
    *h = (struct fs_handle){0};
    return result;
}

/* SYS_PATH_LOCK, for SQLite across the pages sharing the browser session.
 * Each path has at most one holding process, and a lock ends with
 * its process. Taking a lock held elsewhere fails with EBUSY. A process holds
 * at most a few, so one cannot take them all. */
enum { FILE_LOCKS = 32, PROCESS_FILE_LOCKS = 4 };

static struct file_lock {
    const struct fs_space *holder;
    unsigned root;
    struct volume *volume;
    char path[INTERNAL_PATH];
} file_locks[FILE_LOCKS];

void fs_space_close(struct fs_space *s) {
    for (unsigned i = 0; i < FILE_LOCKS; ++i)
        if (file_locks[i].holder == s) file_locks[i].holder = 0;
    for (unsigned i = 0; i < USER_FILE_HANDLE_MAX; ++i)
        if (s->handles[i].kind) (void)close_handle(&s->handles[i]);
    ramfs_destroy_root(s->tmp);
    s->tmp = 0;
    ramfs_destroy_root(s->scratch);
    s->scratch = 0;
    if (s->pool) {
        struct fs_pool **at = &pools;
        while (*at && *at != s->pool) at = &(*at)->next;
        if (*at) *at = s->pool->next;
        vm_cpu_free(s->pool, PAGES(sizeof(*s->pool)));
        s->pool = 0;
    }
}

/* A process's memory, or with no vm the kernel's own: the file server's
 * calls (kernel/remote/ftp_files.c). */
static bool copy_in(struct vm_space *vm, void *out, user_ptr address, size_t size) {
    if (vm) return vm_copy_from_user(vm, out, address, size);
    memcpy(out, (const void *)(uintptr_t)address, size);
    return true;
}

static bool copy_out(struct vm_space *vm, user_ptr address, const void *data, size_t size) {
    if (vm) return vm_copy_to_user(vm, address, data, size);
    memcpy((void *)(uintptr_t)address, data, size);
    return true;
}

static bool writable(struct vm_space *vm, user_ptr address, size_t size) {
    return !vm || vm_accessible(vm, address, size, VM_WRITE);
}

unsigned fs_space_held_pages(const struct fs_space *s) {
    unsigned pages = 0;
    for (unsigned i = 0; s->pool && i < USER_FILE_HANDLE_MAX; ++i)
        pages += s->pool->inodes[i].cache != 0;
    return pages;
}

static int path_from_user(struct vm_space *vm, char *path, user_ptr address, user_ptr length) {
    if (length > USER_PATH_MAX) return USER_ENAMETOOLONG;
    if (!length) return USER_EINVAL;
    if (!copy_in(vm, path, address, length)) return USER_EFAULT;
    if (path[0] != '/' || memchr(path, 0, length)) return USER_EINVAL;
    path[length] = 0;
    /* Canonical absolute paths only: normalization belongs in the C runtime. */
    for (unsigned start = 1; start < length;) {
        unsigned end = start;
        while (end < length && path[end] != '/') ++end;
        unsigned n = end - start;
        if (!n || (n == 1 && path[start] == '.') ||
            (n == 2 && path[start] == '.' && path[start + 1] == '.'))
            return USER_EINVAL;
        if (end == length - 1) return USER_EINVAL;
        start = end + 1;
    }
    return 0;
}

/* path is name or below it. */
static bool under(const char *path, const char *name, size_t length) {
    return strlen(path) >= length && !memcmp(path, name, length) &&
           (!path[length] || path[length] == '/');
}

const char *fs_project(const char *path, char *id) {
    if (!under(path, "/apps", 5) || !path[5]) return 0;
    const char *start = path + 6, *end = strchr(start, '/');
    if (!end) end = start + strlen(start);
    if ((size_t)(end - start) > APP_ID_MAX) return 0;
    memcpy(id, start, end - start);
    id[end - start] = 0;
    return app_id_valid(id) ? end : 0;
}

bool fs_volume_path(const char *path) {
    if (under(path, "/data", 5)) return true;
    char id[APP_ID_MAX + 1];
    const char *part = fs_project(path, id);
    return part && (under(part, "/src", 4) || under(part, "/data", 5));
}

/* Shell can work with any file on the data partition, including a
 * project's program and launcher. Keep FTP writes out of executable paths. */
static bool can_change(const struct fs_space *s, const char *path) {
    if (s->view == FS_SHELL) return true;
    if (s->view != FS_SERVER) return false;
    char id[APP_ID_MAX + 1];
    const char *part = fs_project(path, id);
    return part && *part && strchr(part + 1, '/') && fs_volume_path(path);
}

/* Zero is the browser's session root. Each /tmp is a separate tree, so
 * no path from another process or the file server can ever reach it. */
static unsigned ram_root(const struct fs_space *s, const char *path) {
    return under(path, "/tmp", 4) ? s->tmp : s->scratch;
}

static struct volume *volume_for(struct fs_space *s, const char *path,
                                 char relative[INTERNAL_PATH]) {
    if (s->view == FS_UPDATE) return 0;
    if (under(path, "/data", 5)) {
        if (s->scratch) {
            strcpy(relative, path[5] ? path + 5 : "/");
            return &volumes[TEMP];
        }
        if (full_view(s)) strcpy(relative, path);
        else strcpy(stpcpy(relative, s->data), path + 5);
        return &volumes[DATA];
    }
    if (full_view(s) && under(path, "/apps", 5)) {
        strcpy(relative, path);
        return &volumes[DATA];
    }
    unsigned skip = s->tmp && under(path, "/tmp", 4) ? 4 :
                    s->view == FS_BROWSER && under(path, "/session", 8) ? 8 : 0;
    if (!skip) return 0;
    strcpy(relative, path[skip] ? path + skip : "/");
    return &volumes[TEMP];
}

/* A file another process committed to (littlefs marks it "dusty"), reopened
 * so that it reads the new contents and stops holding the old blocks. */
static bool reopen(struct inode *n) {
    lfs_file_close(&n->volume->fs, &n->file);
    if (!lfs_file_opencfg(&n->volume->fs, &n->file, n->path, LFS_O_RDWR, &n->config)) return true;
    lose(n);
    return false;
}

static struct file_lock *lock_at(struct volume *v, unsigned root, const char *relative) {
    for (struct file_lock *l = file_locks; l < file_locks + FILE_LOCKS; ++l)
        if (l->holder && l->volume == v && l->root == root && !strcmp(l->path, relative)) return l;
    return 0;
}

/* Each process has its own littlefs file for a path, which keeps the contents
 * it opened. So the lock hands contents over: releasing commits the holder's
 * writes and reopens the other processes' files, which would otherwise each
 * keep a whole old copy, and taking reopens the taker's file if another
 * process committed to it since, for all its descriptors. On the temporary
 * volume, a node is shared only within its own RAM directory tree. */
static int32_t file_lock(struct fs_space *s, const char *path, bool take) {
    char relative[INTERNAL_PATH];
    struct volume *v = volume_for(s, path, relative);
    if (!v || !v->mounted) return USER_EINVAL;
    unsigned root = ram_root(s, path), held = 0;
    struct file_lock *l = lock_at(v, root, relative);
    struct inode *n = open_inode(s->pool, v, relative);
    if (!take) {
        if (!l || l->holder != s) return USER_EINVAL;
        l->holder = 0;
        int result = n ? sync_inode(n) : 0;
        for (struct fs_pool *p = pools; p; p = p->next)
            if ((n = open_inode(p, v, relative)) && (n->file.flags & LFS_F_DUSTY)) (void)reopen(n);
        return result;
    }
    if (l) return l->holder == s ? 0 : USER_EBUSY;
    for (unsigned i = FILE_LOCKS; i--;)
        if (!file_locks[i].holder) l = &file_locks[i];
        else held += file_locks[i].holder == s;
    if (!l || held >= PROCESS_FILE_LOCKS) return USER_EAGAIN;
    if (n && (n->file.flags & LFS_F_DUSTY) && !reopen(n)) return USER_EIO;
    *l = (struct file_lock){.holder = s, .root = root, .volume = v};
    strcpy(l->path, relative);
    return 0;
}

/* Kernel settings (/data/settings) are strictly kernel-private (fs_settings_*).
 * Shell's agent config (/data/shell/config.json) is hidden from FTP.
 * Read-only boot-bundle paths are allowlisted per process view so firmware,
 * /system, /bin and /lib/gles stay kernel-only. */
static bool hidden_from(const struct fs_space *s, const char *path) {
    if (full_view(s) && under(path, "/data/settings", 14)) return true;
    return s->view == FS_SERVER && !strcmp(path, "/data/shell/config.json");
}

static bool allowed_resource(const struct fs_space *s, const char *path) {
    if (!strcmp(path, "/")) return true;
    if (under(path, "/certs", 6)) return true;
    if (s->view == FS_UPDATE) return false;
    if (under(path, "/fonts", 6)) return true;
    if ((s->view == FS_BROWSER || s->view == FS_SERVER) && under(path, "/audio", 6)) return true;
    if (full_view(s) && (!strcmp(path, "/lib") || under(path, "/lib/tcc", 8))) return true;
    return false;
}

static const struct runtime_file *public_file(const struct fs_space *s, const char *path) {
    return allowed_resource(s, path) ? runtime_file_find(path) : 0;
}

static bool resource_dir(const struct fs_space *s, const char *path) {
    if (!allowed_resource(s, path)) return false;
    if (!strcmp(path, "/")) return true;
    size_t n = strlen(path);
    for (unsigned i = 0; i < runtime_files_count(); ++i) {
        const char *name = runtime_file_at(i)->name;
        if (!allowed_resource(s, name)) continue;
        if (strlen(name) > n && !memcmp(name, path, n) && name[n] == '/') return true;
    }
    return false;
}

static int inode_info(struct inode *n, struct user_path_info *info) {
    if (n->lost) return USER_EIO;
    lfs_soff_t size = in_ram(n->volume) ? (lfs_soff_t)ramfs_size(n->node)
                                        : lfs_file_size(&n->volume->fs, &n->file);
    *info = (struct user_path_info){USER_PATH_FILE, (uint32_t)size};
    return size < 0 ? size : 0;
}

static int path_info(struct fs_space *s, const char *path, struct user_path_info *info) {
    char relative[INTERNAL_PATH];
    struct volume *v = volume_for(s, path, relative);
    if (v && in_ram(v)) return ramfs_stat(ram_root(s, path), relative, info);
    if (v) {
        if (!v->mounted) return USER_ENODEV;
        /* littlefs commits directory metadata at sync; stat must also see a
           dirty file still held by this process through another descriptor. */
        struct inode *n = open_inode(s->pool, v, relative);
        if (n) return inode_info(n, info);
        struct lfs_info result = {0}; /* lfs_stat gives a directory no size */
        int err = lfs_stat(&v->fs, relative, &result);
        if (!err) *info = (struct user_path_info){result.type, result.size};
        return err;
    }
    const struct runtime_file *file = public_file(s, path);
    if (file) {
        *info = (struct user_path_info){USER_PATH_FILE, file->size};
        return 0;
    }
    if (resource_dir(s, path)) {
        *info = (struct user_path_info){USER_PATH_DIRECTORY, 0};
        return 0;
    }
    return USER_ENOENT;
}

static int open_file(struct fs_space *s, const char *path, unsigned flags) {
    if (!flags) flags = USER_FILE_READ;
    if (!(flags & (USER_FILE_READ | USER_FILE_WRITE)) ||
        ((flags & (USER_FILE_CREATE | USER_FILE_TRUNCATE)) && !(flags & USER_FILE_WRITE)) ||
        ((flags & USER_FILE_EXCLUSIVE) && !(flags & USER_FILE_CREATE)))
        return USER_EINVAL;
    unsigned index = 0;
    while (index < USER_FILE_HANDLE_MAX && s->handles[index].kind) ++index;
    if (index == USER_FILE_HANDLE_MAX) return USER_EMFILE;
    struct fs_handle *h = &s->handles[index];
    char relative[INTERNAL_PATH];
    struct volume *v = volume_for(s, path, relative);
    if (!v) {
        if (flags & ~(USER_FILE_READ | USER_FILE_DIRECTORY)) return USER_EROFS;
        const struct runtime_file *file = public_file(s, path);
        if (flags & USER_FILE_DIRECTORY) {
            if (!resource_dir(s, path)) return file ? USER_ENOTDIR : USER_ENOENT;
            h->kind = RESOURCE_DIR;
            strcpy(h->path, path);
        } else {
            if (!file) return resource_dir(s, path) ? USER_EISDIR : USER_ENOENT;
            h->kind = RESOURCE;
            h->object = (void *)file;
        }
    } else {
        if (!v->mounted) return USER_ENODEV;
        if (flags & USER_FILE_DIRECTORY) {
            if (flags != (USER_FILE_READ | USER_FILE_DIRECTORY)) return USER_EINVAL;
            struct directory *dir = &s->pool->directories[index];
            int err = in_ram(v) ? ramfs_open_dir(ram_root(s, path), relative, &dir->node)
                                : lfs_dir_open(&v->fs, &dir->dir, relative);
            if (err) return err;
            dir->volume = v;
            if (!in_ram(v)) strcpy(dir->path, relative);
            h->kind = DISK_DIR;
            h->object = dir;
            strcpy(h->path, path);
        } else {
            /* A free handle leaves a free inode: each open one has a handle. */
            struct inode *n = open_inode(s->pool, v, relative), *unused = s->pool->inodes;
            while (unused->volume) ++unused;
            if (in_ram(v)) {
                unsigned node;
                int err = ramfs_open(ram_root(s, path), relative, flags, &node);
                if (err) return err;
                for (unsigned i = 0; i < USER_FILE_HANDLE_MAX && !n; ++i)
                    if (s->pool->inodes[i].volume == v && s->pool->inodes[i].node == node)
                        n = &s->pool->inodes[i];
                if (n) ramfs_release(node); /* the inode holds the node already */
                else *(n = unused) = (struct inode){.volume = v, .node = node};
            } else if (n) {
                if ((flags & USER_FILE_CREATE) && (flags & USER_FILE_EXCLUSIVE)) return USER_EEXIST;
                int err = flags & USER_FILE_TRUNCATE ? lfs_file_truncate(&v->fs, &n->file, 0) : 0;
                if (err) return err;
            } else {
                unsigned char *cache = vm_cpu_alloc(1);
                if (!cache) return USER_ENOMEM;
                n = unused;
                *n = (struct inode){.volume = v, .cache = cache, .config.buffer = cache};
                bool writes = fs_volume_path(path) || can_change(s, path);
                int options = (writes ? LFS_O_RDWR : LFS_O_RDONLY) |
                              (flags & USER_FILE_CREATE ? LFS_O_CREAT : 0) |
                              (flags & USER_FILE_EXCLUSIVE ? LFS_O_EXCL : 0) |
                              (flags & USER_FILE_TRUNCATE ? LFS_O_TRUNC : 0);
                int err = lfs_file_opencfg(&v->fs, &n->file, relative, options, &n->config);
                if (err) {
                    vm_cpu_free(cache, 1);
                    *n = (struct inode){0};
                    return err;
                }
                strcpy(n->path, relative);
            }
            ++n->refs;
            h->kind = DISK_FILE;
            h->object = n;
        }
    }
    h->flags = flags;
    h->position = 0;
    return (int)index + 1;
}

static int file_info(struct fs_handle *h, struct user_path_info *info) {
    if (h->kind == RESOURCE)
        *info = (struct user_path_info){USER_PATH_FILE, ((struct runtime_file *)h->object)->size};
    else if (h->kind == DISK_FILE) return inode_info(h->object, info);
    else *info = (struct user_path_info){USER_PATH_DIRECTORY, 0};
    return 0;
}

static bool child_name(const struct fs_space *s, const char *parent, unsigned index,
                       struct user_file_entry *entry) {
    const struct runtime_file *f = runtime_file_at(index);
    if (!f || !allowed_resource(s, f->name)) return false;
    size_t n = strlen(parent);
    if (memcmp(parent, f->name, n) || (n > 1 && f->name[n] != '/')) return false;
    const char *child = f->name + n + (n > 1);
    if (!*child) return false;
    unsigned len = 0;
    while (child[len] && child[len] != '/') ++len;
    *entry = (struct user_file_entry){
        child[len] ? USER_PATH_DIRECTORY : USER_PATH_FILE, child[len] ? 0 : f->size, {0}};
    memcpy(entry->name, child, len);
    return true;
}

static int read_directory(const struct fs_space *s, struct fs_handle *h,
                          struct user_file_entry *entry) {
    if (h->kind == DISK_DIR && in_ram(((struct directory *)h->object)->volume)) {
        struct directory *dir = h->object;
        return ramfs_read_dir(dir->node, &dir->position, entry);
    }
    if (h->kind == DISK_DIR) {
        struct directory *dir = h->object;
        if (dir->lost) return USER_EIO;
        struct lfs_info info;
        int err;
        /* littlefs lists a directory itself and its parent, which no SOS2
         * directory does. */
        while ((err = lfs_dir_read(&dir->volume->fs, &dir->dir, &info)) > 0) {
            if (!strcmp(info.name, ".") || !strcmp(info.name, "..")) continue;
            char path[USER_PATH_MAX + LFS_NAME_MAX + 2];
            strcpy(stpcpy(stpcpy(path, h->path), "/"), info.name);
            if (!hidden_from(s, path)) break;
        }
        if (err <= 0) return err;
        *entry = (struct user_file_entry){info.type, info.size, {0}};
        strcpy(entry->name, info.name);
        return 1;
    }
    if (h->kind != RESOURCE_DIR) return USER_ENOTDIR;
    bool root = !strcmp(h->path, "/");
    const char *names[3];
    unsigned mounts = 0;
    if (s->view != FS_UPDATE) names[mounts++] = "data";
    if (s->tmp) names[mounts++] = "tmp";
    if (full_view(s)) names[mounts++] = "apps";
    else if (s->view == FS_BROWSER) names[mounts++] = "session";
    if (root && h->position < mounts) {
        *entry = (struct user_file_entry){USER_PATH_DIRECTORY, 0, {0}};
        strcpy(entry->name, names[h->position++]);
        return 1;
    }
    while (h->position < (root ? mounts : 0u) + runtime_files_count()) {
        unsigned index = h->position++ - (root ? mounts : 0);
        if (!child_name(s, h->path, index, entry)) continue;
        if (root && (!strcmp(entry->name, "data") || !strcmp(entry->name, "tmp") ||
                     !strcmp(entry->name, "apps") || !strcmp(entry->name, "session"))) continue;
        bool duplicate = false;
        for (unsigned i = 0; i < index; ++i) {
            struct user_file_entry before;
            if (child_name(s, h->path, i, &before) && !strcmp(before.name, entry->name)) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) return 1;
    }
    return 0;
}

/* In out, what a file named name is called once from is renamed to to: 1, 0 for
 * one that is neither from nor below it, or USER_ENAMETOOLONG. */
static int renamed(const char *name, const char *from, const char *to, char out[INTERNAL_PATH]) {
    size_t length = strlen(from);
    if (!under(name, from, length)) return 0;
    if (strlen(to) + strlen(name + length) >= INTERNAL_PATH) return USER_ENAMETOOLONG;
    strcpy(stpcpy(out, to), name + length);
    return 1;
}

/* Gives every process's open files, directories and locks their names after a
 * rename, since pages share the browser profile, or before it only checks
 * that they can have them. */
static int follow_rename(struct volume *v, unsigned root, const char *from, const char *to,
                         bool done) {
    char name[INTERNAL_PATH];
    int moves;
    for (struct fs_pool *p = pools; p; p = p->next)
        for (unsigned i = 0; i < USER_FILE_HANDLE_MAX; ++i) {
            struct inode *n = &p->inodes[i];
            struct directory *d = &p->directories[i];
            if (n->volume == v && (moves = renamed(n->path, from, to, name))) {
                if (moves < 0) return moves;
                bool itself = !strcmp(n->path, from);
                if (done) strcpy(n->path, name);
                /* littlefs detaches an open file whose own entry moves, so later
                 * writes and syncs would silently persist nothing. Its data was
                 * synced before: reopen it under the new name. Files inside a
                 * renamed directory keep valid handles. */
                if (done && itself) (void)reopen(n);
            }
            if (d->volume == v && (moves = renamed(d->path, from, to, name))) {
                if (moves < 0) return moves;
                if (done) strcpy(d->path, name);
            }
        }
    for (struct file_lock *l = file_locks; l < file_locks + FILE_LOCKS; ++l) {
        if (!l->holder || l->volume != v || l->root != root) continue;
        if (!(moves = renamed(l->path, from, to, name))) continue;
        if (moves < 0) return moves;
        struct file_lock *other = done ? 0 : lock_at(v, root, name);
        if (other && other != l) return USER_EBUSY;
        if (done) strcpy(l->path, name);
    }
    return 0;
}

static int path_operation(struct fs_space *s, uint32_t number, const char *path,
                          const char *other) {
    char from[INTERNAL_PATH], to[INTERNAL_PATH];
    struct volume *v = volume_for(s, path, from);
    if (!v) return USER_EROFS;
    if (!v->mounted) return USER_ENODEV;
    if (!strcmp(path, "/data") || !strcmp(path, "/apps") || !strcmp(from, "/")) return USER_EBUSY;
    unsigned root = ram_root(s, path);
    if (number == SYS_PATH_MKDIR)
        return in_ram(v) ? ramfs_mkdir(root, from) : lfs_mkdir(&v->fs, from);
    if (number == SYS_PATH_REMOVE)
        return in_ram(v) ? ramfs_remove(root, from) : remove_entry(v, from);
    if (volume_for(s, other, to) != v || ram_root(s, other) != root) return USER_EXDEV;
    bool same = !strcmp(from, to);
    if (!in_ram(v)) {
        if (!strcmp(other, "/data") || !strcmp(other, "/apps")) return USER_EBUSY;
        /* littlefs would detach a directory moved below itself, losing the whole
         * subtree and leaking its blocks permanently. Paths are canonical here. */
        if (!same && under(to, from, strlen(from))) return USER_EINVAL;
    }
    int err = follow_rename(v, root, from, to, false);
    if (err) return err;
    /* Publish dirty inline data before moving its directory entry. Otherwise
     * a later file close can commit the pre-rename entry and lose the write. */
    for (struct fs_pool *p = pools; p; p = p->next)
        for (struct inode *n = p->inodes; n < p->inodes + USER_FILE_HANDLE_MAX; ++n)
            if (n->volume == v && (under(n->path, from, strlen(from)) || !strcmp(n->path, to)) &&
                (err = sync_inode(n)))
                return err;
    err = in_ram(v) ? ramfs_rename(root, from, to) : lfs_rename(&v->fs, from, to);
    if (err || same) return err;
    forget_file(v, to); /* the replaced file or empty directory */
    return follow_rename(v, root, from, to, true);
}

static int32_t call(struct fs_space *s, struct vm_space *vm, uint32_t number, user_ptr a,
                    user_ptr b, user_ptr c, user_ptr d) {
    char path[USER_PATH_MAX + 1], other[USER_PATH_MAX + 1];
    if (number == SYS_FILE_OPEN || number == SYS_PATH_MKDIR || number == SYS_PATH_REMOVE ||
        number == SYS_PATH_RENAME || number == SYS_PATH_INFO || number == SYS_VOLUME_INFO ||
        number == SYS_PATH_LOCK) {
        int err = path_from_user(vm, path, a, b);
        if (err) return err;
        bool modifying =
            (number == SYS_FILE_OPEN && (c & ~(USER_FILE_READ | USER_FILE_DIRECTORY))) ||
            number == SYS_PATH_MKDIR || number == SYS_PATH_REMOVE || number == SYS_PATH_RENAME ||
            number == SYS_PATH_LOCK;
        if (under(path, "/apps", 5) && modifying && !can_change(s, path)) return USER_EROFS;
        if (hidden_from(s, path)) return modifying ? USER_EROFS : USER_ENOENT;
        if (number == SYS_FILE_OPEN) return c > 63u ? USER_EINVAL : open_file(s, path, (uint32_t)c);
        if (number == SYS_PATH_LOCK) return c > 1u ? USER_EINVAL : file_lock(s, path, c);
        if (number == SYS_PATH_INFO) {
            struct user_path_info info;
            err = path_info(s, path, &info);
            if (err) return err;
            return copy_out(vm, c, &info, sizeof(info)) ? 0 : USER_EFAULT;
        }
        if (number == SYS_VOLUME_INFO) {
            struct user_path_info file;
            err = path_info(s, path, &file);
            if (err) return err;
            char relative[INTERNAL_PATH];
            struct volume *volume = volume_for(s, path, relative);
            struct user_volume_info info = {BLOCK, (runtime_files_size() + BLOCK - 1) / BLOCK, 0,
                                            USER_PATH_MAX, 1};
            if (volume && in_ram(volume)) {
                info.blocks = ramfs_pages();
                info.free_blocks = ramfs_free_pages();
                info.read_only = 0;
            } else if (volume) {
                lfs_ssize_t used = lfs_fs_size(&volume->fs);
                if (used < 0) return used;
                if ((uint32_t)used > volume->fs.block_count) return USER_EIO;
                info.blocks = volume->fs.block_count;
                info.free_blocks = info.blocks - used;
                info.read_only = !fs_volume_path(path) && !can_change(s, path);
            }
            return copy_out(vm, c, &info, sizeof(info)) ? 0 : USER_EFAULT;
        }
        if (number == SYS_PATH_RENAME) {
            err = path_from_user(vm, other, c, d);
            if (err) return err;
            if (under(other, "/apps", 5) && !can_change(s, other))
                return USER_EROFS;
            if (hidden_from(s, other)) return USER_EROFS;
            /* Keep FTP from renaming /data/shell to expose config.json. */
            if (s->view == FS_SERVER && !strcmp(path, "/data/shell")) return USER_EBUSY;
        }
        err = path_operation(s, number, path, other);
        if (!err && full_view(s)) {
            app_changed(path);
            if (number == SYS_PATH_RENAME) app_changed(other);
        }
        return err;
    }
    if (!a || a > USER_FILE_HANDLE_MAX || !s->handles[a - 1].kind) return USER_EBADF;
    struct fs_handle *h = &s->handles[a - 1];
    /* Closing never depends on the file's state, so a failed handle is always released. */
    if (number == SYS_FILE_CLOSE) return close_handle(h);
    struct user_path_info info;
    int err = file_info(h, &info);
    if (err) return err;
    struct inode *n = h->kind == DISK_FILE ? h->object : 0;
    bool ram = n && in_ram(n->volume);
    switch (number) {
        case SYS_FILE_SIZE: return info.type == USER_PATH_FILE ? (int32_t)info.size : USER_EISDIR;
        case SYS_FILE_NEXT: {
            if (!writable(vm, b, sizeof(struct user_file_entry))) return USER_EFAULT;
            struct user_file_entry entry;
            int result = read_directory(s, h, &entry);
            if (result > 0 && !copy_out(vm, b, &entry, sizeof(entry))) return USER_EFAULT;
            return result;
        }
        case SYS_FILE_READ: {
            if (info.type != USER_PATH_FILE) return USER_EISDIR;
            if (!(h->flags & USER_FILE_READ)) return USER_EBADF;
            if (c > USER_FILE_IO_MAX) return USER_EINVAL;
            /* A handle keeps no offset: each read and write names its own. */
            uint32_t count = d >= info.size ? 0 : info.size - (uint32_t)d, offset = (uint32_t)d;
            if (count > c) count = (uint32_t)c;
            if (!count) return 0;
            if (!writable(vm, b, count)) return USER_EFAULT;
            /* The kernel's own calls read straight into their buffer. */
            void *into = vm ? transfer : (void *)(uintptr_t)b;
            const void *data = into;
            if (ram) {
                err = ramfs_read(n->node, offset, into, count);
                if (err < 0) return err;
                count = (unsigned)err;
            } else if (n) {
                err = lfs_file_seek(&n->volume->fs, &n->file, offset, LFS_SEEK_SET);
                if (err < 0) return err;
                err = lfs_file_read(&n->volume->fs, &n->file, into, count);
                if (err < 0) return err;
                count = (unsigned)err;
            } else data = (const unsigned char *)runtime_file_data(h->object) + offset;
            if ((vm || data != into) && !copy_out(vm, b, data, count)) return USER_EFAULT;
            return (int32_t)count;
        }
        case SYS_FILE_WRITE:
            if (info.type != USER_PATH_FILE) return USER_EISDIR;
            if (!n) return USER_EROFS;
            if (!(h->flags & USER_FILE_WRITE)) return USER_EBADF;
            if (c > USER_FILE_IO_MAX) return USER_EINVAL;
            if (vm && !copy_in(vm, transfer, b, c)) return USER_EFAULT;
            if (!c) return 0;
            {
                /* The kernel's own calls write straight from their buffer. */
                const void *from = vm ? transfer : (const void *)(uintptr_t)b;
                /* USER_FILE_END: at the file's end, wherever that is now. */
                user_ptr offset = d == USER_FILE_END ? info.size : d;
                uint32_t limit = ram ? RAMFS_FILE_MAX : n->volume->fs.file_max;
                if (offset > limit || c > limit - offset) return USER_EFBIG;
                if (ram) return ramfs_write(n->node, (uint32_t)offset, from, (uint32_t)c);
                err = lfs_file_seek(&n->volume->fs, &n->file, (lfs_soff_t)offset, LFS_SEEK_SET);
                if (err < 0) return err;
                return lfs_file_write(&n->volume->fs, &n->file, from, (lfs_size_t)c);
            }
        case SYS_FILE_TRUNCATE:
            if (info.type != USER_PATH_FILE) return USER_EISDIR;
            if (!n) return USER_EROFS;
            if (!(h->flags & USER_FILE_WRITE)) return USER_EBADF;
            if (b > (ram ? RAMFS_FILE_MAX : n->volume->fs.file_max)) return USER_EFBIG;
            if (!ram) return lfs_file_truncate(&n->volume->fs, &n->file, (lfs_off_t)b);
            ramfs_truncate(n->node, (uint32_t)b);
            return 0;
        case SYS_FILE_SYNC:
            if (!n || ram) return 0;
            err = sync_inode(n);
            if (!err && (h->flags & USER_FILE_WRITE)) app_changed(n->path);
            return err;
        default: return USER_ENOSYS;
    }
}

/* littlefs's errors are Linux's errno values, and so are the ABI's but for
 * these; a corrupt volume is an I/O error to a program. */
static int error(int value) {
    return value == LFS_ERR_CORRUPT       ? USER_EIO
           : value == LFS_ERR_NOTEMPTY    ? USER_ENOTEMPTY
           : value == LFS_ERR_NAMETOOLONG ? USER_ENAMETOOLONG
                                          : value;
}

/* Whatever littlefs answered leaves as the ABI's error, converted here alone. */
int32_t fs_call(struct fs_space *s, struct vm_space *vm, uint32_t number, user_ptr a, user_ptr b,
                user_ptr c, user_ptr d) {
    return error(call(s, vm, number, a, b, c, d));
}
