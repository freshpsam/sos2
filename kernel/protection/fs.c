#include "fs.h"
#include "block.h"
#include "runtime_files.h"
#include "platform.h"
#include "page_alloc.h"
#include "kernel_io.h"
#include "lfs.h"
#include "ramfs.h"
#include "system_store.h"
#include "userdata_apps.h"

enum {
    BLOCK = 4096,
    /* littlefs's caches, a block each: it programs a file's data as its cache
     * fills, so writes reach the eMMC a block at a time, in one transfer where
     * the driver can (include/emmc_store.h), and it reads metadata a block at
     * a time. With 512 bytes the Nexus 5 moved a sector per command. */
    CACHE = 4096,
    /* The browser keeps its working cookie and storage database here
     * (programs/browser/web_state.cpp): up to 6 MiB, with its journal and
     * the copies it seeds and saves. */
    TEMP_BYTES = 24 * 1024 * 1024,
    RESERVE_BYTES = 64 * 1024,
    INTERNAL_PATH = USER_PATH_MAX + FS_ROOT_MAX,
    RESOURCE = 1,
    RESOURCE_DIR = 2,
    DISK_FILE = 3,
    DISK_DIR = 4,
    BLOCKS_CACHED = 256
};

/* Each lookahead window littlefs fills by traversing the whole volume, every
 * file's block list included: on the eMMC, thousands of sector reads. One of
 * 32768 blocks (128 MiB) makes them rare; 1024 had each database save the
 * browser makes on the Nexus 5 rescan the volume once or twice. */
struct volume {
    lfs_t fs;
    struct lfs_config config;
    unsigned char *memory;
    bool mounted;
    unsigned blocks; /* physical capacity, including during a size-discovering mount */
    unsigned char read_cache[CACHE], write_cache[CACHE], lookahead[4096];
};

/* A lost inode could not be reopened after a rename: its littlefs file is
 * closed and every operation except close fails. Its cache is a page of its
 * own while it is open: a process's 64 would take 256 KiB. On the temporary
 * volume an inode holds a ramfs node instead, one for each node a process
 * has open; such an inode is never lost and keeps no path. */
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

struct directory {
    struct volume *volume;
    lfs_dir_t dir;
    /* On the temporary volume: its node, and how far a listing got. */
    unsigned node;
    uint64_t position;
    bool used, lost;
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
#define POOL_PAGES ((unsigned)((sizeof(struct fs_pool) + PAGE_SIZE - 1) / PAGE_SIZE))

/* The data volume is littlefs on disk or, in a temporary session, RAM.
 * The temporary volume is always RAM. Both use absolute internal paths.
 * A program sees only its roots, mapped by volume_for. */
static const char *const system_dirs[] = {SYSTEM_PROGRAM_DIRS};
enum { DATA, TEMP, VOLUMES };
/* Cached: littlefs reads its caches a byte at a time (CRCs, metadata), which
 * in the kernel's uncached data made every file operation milliseconds long.
 * Only CPU 0 runs the file system. */
static struct volume volumes[VOLUMES] __attribute__((section(".cpu_private")));
static unsigned char *temporary;

static bool in_ram(const struct volume *v) { return v == &volumes[TEMP]; }

/* CPU-only buffers are cached: every file read and write copies through them. */
static unsigned char *transfer;

/* The disk volume's blocks as last read, 1 MiB direct-mapped by number. To
 * find each next block of a file littlefs reads a few words from some ten
 * blocks of its skip list: reading 12 MB took 8,300 commands and 2.6 s on the
 * Nexus 5, before the browser's first request after boot. A write drops the
 * block, so littlefs's check of what it programmed reads the device. */
static unsigned char *block_cache;
static uint32_t cached_block[BLOCKS_CACHED] __attribute__((section(".cpu_private"))); /* + 1 */

enum { SESSION_BYTES = 32 * 1024 * 1024 };

static unsigned char *session_memory;
static bool session_only;

enum storage { STORAGE_RAM, STORAGE_DISK, STORAGE_INSTALLED };

/* sos2.storage=ram, disk (the default) or installed: the installed system's
 * data volume (include/system_store.h), or a standalone data disk. The
 * installed image shares its resource bundle with the RAM image. */
static enum storage storage_requested(const struct platform_devices *devices) {
    /* Also carry the policy in the immutable boot bundle: loader-added Android
     * arguments can exceed the bounded command-line handoff. Losing that text
     * must never turn a RAM-only image into one that accesses persistent media. */
    const struct runtime_file *policy = runtime_file_find("/system/storage-mode");
    if (policy && (policy->size != 4 || memcmp(runtime_file_data(policy), "RAM1", 4)))
        panic("invalid storage policy");
    size_t n;
    const char *value = boot_argument(devices ? devices->bootargs : "", "sos2.storage=", &n);
    bool seen = value != 0;
    enum storage mode = STORAGE_DISK;
    if (seen) {
        if (n == 3 && !memcmp(value, "ram", 3)) mode = STORAGE_RAM;
        else if (n == 9 && !memcmp(value, "installed", 9)) mode = STORAGE_INSTALLED;
        else if (n != 4 || memcmp(value, "disk", 4)) panic("unknown sos2.storage mode");
    }
    if (policy && seen && mode == STORAGE_DISK) panic("conflicting storage policy");
    return policy && !seen ? STORAGE_RAM : mode;
}

static bool range(const struct lfs_config *c, lfs_block_t block, lfs_off_t off, lfs_size_t size) {
    struct volume *v = c->context;
    return block < v->blocks && off <= BLOCK && size <= BLOCK - off && !(off % 512) && !(size % 512);
}

/* RAM volumes never block, but littlefs extends a file (truncate or a write
 * past EOF) one byte per call; and the eMMC drivers finish a sector's read
 * before their first yield, so a traversal (lookahead above) reads on
 * without one. Yield every 2 ms, so neither holds CPU 0's loop and every
 * other system call. A no-op outside the service worker. */
static uint64_t yield_at;

static void yield_due(void) {
    if (time_us() - yield_at < 2000) return;
    kernel_io_wait();
    yield_at = time_us();
}

static int read_block(const struct lfs_config *c, lfs_block_t block, lfs_off_t off, void *data,
                      lfs_size_t size) {
    if (!range(c, block, off, size)) return LFS_ERR_IO;
    struct volume *v = c->context;
    yield_due();
    if (v->memory) {
        memcpy(data, v->memory + block * BLOCK + off, size);
        return 0;
    }
    if (!block_cache)
        return block_read((uint64_t)block * 8 + off / 512, data, size / 512) ? 0 : LFS_ERR_IO;
    unsigned slot = block % BLOCKS_CACHED;
    unsigned char *cached = block_cache + (size_t)slot * BLOCK;
    if (cached_block[slot] != block + 1) {
        cached_block[slot] = 0;
        if (!block_read((uint64_t)block * 8, cached, BLOCK / 512)) return LFS_ERR_IO;
        cached_block[slot] = block + 1;
    }
    memcpy(data, cached + off, size);
    return 0;
}

static void block_forget(lfs_block_t block) {
    unsigned slot = block % BLOCKS_CACHED;
    if (cached_block[slot] == block + 1) cached_block[slot] = 0;
}

static int write_block(const struct lfs_config *c, lfs_block_t block, lfs_off_t off,
                       const void *data, lfs_size_t size) {
    if (!range(c, block, off, size)) return LFS_ERR_IO;
    struct volume *v = c->context;
    if (v->memory) {
        yield_due();
        memcpy(v->memory + block * BLOCK + off, data, size);
        return 0;
    }
    block_forget(block);
    return block_write((uint64_t)block * 8 + off / 512, data, size / 512) ? 0 : LFS_ERR_IO;
}

static int erase_block(const struct lfs_config *c, lfs_block_t block) {
    struct volume *v = c->context;
    if (block >= v->blocks) return LFS_ERR_IO;
    if (v->memory) {
        yield_due();
        memset(v->memory + block * BLOCK, 0xff, BLOCK);
    } else block_forget(block);
    /* Sector devices overwrite directly. littlefs permits undefined erased
     * contents and validates erased metadata with its forward CRC. */
    return 0;
}

static int sync_blocks(const struct lfs_config *c) {
    struct volume *v = c->context;
    return v->memory || block_sync() ? 0 : LFS_ERR_IO;
}

static void configure(struct volume *v, unsigned count) {
    v->blocks = count;
    v->config = (struct lfs_config){.context = v,
                                    .read = read_block,
                                    .prog = write_block,
                                    .erase = erase_block,
                                    .sync = sync_blocks,
                                    .read_size = 512,
                                    .prog_size = 512,
                                    .block_size = BLOCK,
                                    .block_count = count,
                                    .file_max = RAMFS_FILE_MAX,
                                    .block_cycles = -1,
                                    .cache_size = CACHE,
                                    .lookahead_size = sizeof(v->lookahead),
                                    .read_buffer = v->read_cache,
                                    .prog_buffer = v->write_cache,
                                    .lookahead_buffer = v->lookahead};
}

/* Settings must save even when pages have filled the data volume. A reserve
 * file keeps space aside; a settings write that runs out of space releases it
 * and retries, and the reserve is restored when space is available again. */
static const char reserve_path[] = "/data/settings/reserve";

static void ensure_reserve(struct volume *v) {
    lfs_file_t file;
    unsigned char cache[CACHE];
    struct lfs_file_config config = {.buffer = cache};
    if (lfs_file_opencfg(&v->fs, &file, reserve_path, LFS_O_RDWR | LFS_O_CREAT, &config)) return;
    if (lfs_file_size(&v->fs, &file) < RESERVE_BYTES)
        lfs_file_truncate(&v->fs, &file, RESERVE_BYTES);
    lfs_file_close(&v->fs, &file);
}

/* Shell can move or replace a program's folder. Restore missing folders
 * without letting a name conflict or full disk hide the rest of the volume. */
static void prepare_data(struct volume *v) {
    (void)lfs_mkdir(&v->fs, "/data/settings");
    for (unsigned i = 0; i < sizeof(system_dirs) / sizeof(*system_dirs); ++i) {
        char path[FS_ROOT_MAX];
        strcpy(stpcpy(path, "/data/"), system_dirs[i]);
        (void)lfs_mkdir(&v->fs, path);
    }
    ensure_reserve(v);
}

lfs_t *fs_userdata(void) { return fs_persistent_ready() ? &volumes[DATA].fs : 0; }
lfs_t *fs_app_volume(void) { return volumes[DATA].mounted ? &volumes[DATA].fs : 0; }

static bool userdata_layout(struct volume *v) {
    char marker[USERDATA_LAYOUT_BYTES];
    struct lfs_info dir;
    const char *paths[] = {"/apps", "/data"};
    if (lfs_getattr(&v->fs, "/", USERDATA_LAYOUT_ATTR, marker, sizeof(marker)) != sizeof(marker) ||
        memcmp(marker, USERDATA_LAYOUT, sizeof(marker)) || v->fs.block_count > v->blocks)
        return false;
    for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]); ++i)
        if (lfs_stat(&v->fs, paths[i], &dir) || dir.type != LFS_TYPE_DIR) return false;
    return v->fs.file_max == USERDATA_FILE_MAX && !lfs_fs_grow(&v->fs, v->blocks);
}

void fs_init(const struct platform_devices *devices) {
    enum storage mode = storage_requested(devices);
    if (!transfer && !(transfer = vm_cpu_alloc((USER_FILE_IO_MAX + PAGE_SIZE - 1) / PAGE_SIZE)))
        panic("file transfer buffer allocation");
    /* Never reuse a prior session's files or credentials on reinitialization.
     * The allocator zeroes new allocations. */
    if (session_memory) {
        vm_cpu_free(session_memory, SESSION_BYTES / PAGE_SIZE);
        session_memory = 0;
    }
    if (temporary) vm_cpu_free(temporary, TEMP_BYTES / PAGE_SIZE);
    if (!(temporary = vm_cpu_alloc(TEMP_BYTES / PAGE_SIZE)))
        panic("not enough memory for temporary storage");
    memset(volumes, 0, sizeof(volumes)); /* Per-process file tables are allocated zeroed. */
    /* Without its system store, which an eMMC failure stops, the installed
     * system has no volume. */
    if (mode == STORAGE_INSTALLED && !system_store_sectors(SYSTEM_USERDATA)) mode = STORAGE_RAM;
    /* Decide before even probing the controller. A RAM session must also
     * leave an attached, valid SOS2 disk entirely untouched. */
    bool disk = mode != STORAGE_RAM && block_init(devices);
    uint64_t sectors = disk ? block_sectors() : 0;
    struct volume *v = &volumes[DATA];
    if (disk && sectors >= 4096 && sectors <= UINT32_MAX && !(sectors % 8)) {
        memset(cached_block, 0, sizeof(cached_block));
        /* Without the memory, reads go straight to the device. */
        if (!block_cache) block_cache = vm_cpu_alloc(BLOCKS_CACHED * BLOCK / PAGE_SIZE);
        configure(v, (unsigned)(sectors / 8));
        v->config.block_count = 0; /* read the provisioned image's size before growing */
        v->config.file_max = USERDATA_FILE_MAX;
        v->mounted = lfs_mount(&v->fs, &v->config) == 0;
        if (v->mounted && !userdata_layout(v)) {
            lfs_unmount(&v->fs);
            v->mounted = false;
        }
    }
    /* An installed system whose volume is unavailable runs as a RAM session. */
    session_only = mode == STORAGE_RAM || (mode == STORAGE_INSTALLED && !v->mounted);
    if (session_only) {
        session_memory = vm_cpu_alloc(SESSION_BYTES / PAGE_SIZE);
        if (!session_memory) panic("not enough memory for session storage");
        memset(v, 0, sizeof(*v));
        v->memory = session_memory;
        configure(v, SESSION_BYTES / BLOCK);
        if (lfs_format(&v->fs, &v->config) || lfs_mount(&v->fs, &v->config) ||
            lfs_mkdir(&v->fs, "/apps") || lfs_mkdir(&v->fs, "/data"))
            panic("session filesystem initialization");
        v->mounted = true;
    }
    if (v->mounted) prepare_data(v);
    v = &volumes[TEMP];
    v->memory = temporary;
    if (!ramfs_init(temporary, TEMP_BYTES)) panic("temporary filesystem initialization");
    v->mounted = true;
}

static bool full_view(const struct fs_space *s) {
    return s->view == FS_SHELL || s->view == FS_SERVER;
}

bool fs_space_init(struct fs_space *s, const char *name, bool app, bool testing) {
    *s = (struct fs_space){0};
    if (!name) s->view = FS_SERVER;
    else if (!app && !strcmp(name, "shell")) s->view = FS_SHELL;
    else if (!app && !strcmp(name, "browser")) s->view = FS_BROWSER;
    if (name && !app_id_valid(name)) return false;
    /* fs_space_close releases the tables, including after a failed start. */
    struct fs_pool *pool = vm_cpu_alloc(POOL_PAGES);
    if (!pool) return false;
    s->pool = pool;
    pool->next = pools;
    pools = pool;
    if (!name) return true;
    if (testing) {
        s->scratch = ramfs_private_root();
        if (!s->scratch) return false;
    } else if (app) strcpy(stpcpy(stpcpy(s->data, "/apps/"), name), "/data");
    else if (!full_view(s)) strcpy(stpcpy(s->data, "/data/"), name);
    if (s->data[0] && volumes[DATA].mounted) (void)lfs_mkdir(&volumes[DATA].fs, s->data);
    s->tmp = ramfs_private_root();
    return s->tmp != 0;
}

/* A removed or replaced file: littlefs gives its blocks back to the
 * allocator unless a handle has unsynced writes, so no handle, in any
 * process, may read them again. Each becomes lost (EIO), its name forgotten,
 * so the next open finds the file now at that path. */
static void forget_file(struct volume *v, const char *relative) {
    for (struct fs_pool *p = pools; p; p = p->next) {
        for (unsigned i = 0; i < USER_FILE_HANDLE_MAX; ++i) {
            struct inode *n = &p->inodes[i];
            if (n->volume != v || n->lost || strcmp(n->path, relative)) continue;
            lfs_file_close(&v->fs, &n->file);
            n->lost = true;
            n->path[0] = 0;
        }
        for (unsigned i = 0; i < USER_FILE_HANDLE_MAX; ++i) {
            struct directory *d = &p->directories[i];
            if (!d->used || d->volume != v || d->lost || strcmp(d->path, relative)) continue;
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

bool fs_persistent_ready(void) { return !session_only && volumes[DATA].mounted; }

bool fs_session_only(void) { return session_only; }

static const char *const setting_paths[FS_SETTING_COUNT] = {
    "/data/settings/wifi", "/data/settings/clock", "/data/settings/battery"};
static const char *const pending_paths[FS_SETTING_COUNT] = {
    "/data/settings/wifi.pending", "/data/settings/clock.pending",
    "/data/settings/battery.pending"};

int32_t fs_settings_read(enum fs_setting key, void *out, unsigned capacity) {
    if ((unsigned)key >= FS_SETTING_COUNT) return USER_EINVAL;
    struct volume *v = &volumes[DATA];
    if (!v->mounted) return USER_ENODEV;
    if (!out || !capacity || capacity > 1024) return USER_EINVAL;
    lfs_file_t file;
    unsigned char cache[CACHE];
    struct lfs_file_config config = {.buffer = cache};
    int result = lfs_file_opencfg(&v->fs, &file, setting_paths[key], LFS_O_RDONLY, &config);
    if (result) return result == LFS_ERR_CORRUPT ? USER_EIO : result;
    lfs_soff_t size = lfs_file_size(&v->fs, &file);
    if (size < 0) result = USER_EIO;
    else if (size > (lfs_soff_t)capacity) result = USER_EFBIG;
    else {
        result = lfs_file_read(&v->fs, &file, out, (unsigned)size);
        if (result != size) result = USER_EIO;
    }
    int closed = lfs_file_close(&v->fs, &file);
    if (closed) result = USER_EIO;
    volatile unsigned char *wipe = cache;
    for (unsigned i = 0; i < sizeof(cache); ++i) wipe[i] = 0;
    return result;
}

static int write_setting(struct volume *v, enum fs_setting key, const void *data, unsigned size) {
    lfs_file_t file;
    unsigned char cache[CACHE];
    struct lfs_file_config config = {.buffer = cache};
    int result = lfs_file_opencfg(&v->fs, &file, pending_paths[key],
                                  LFS_O_WRONLY | LFS_O_CREAT | LFS_O_TRUNC, &config);
    if (result) return result;
    lfs_ssize_t written = lfs_file_write(&v->fs, &file, data, size);
    result = written == (lfs_ssize_t)size ? 0 : written < 0 ? (int)written : LFS_ERR_IO;
    if (!result) result = lfs_file_sync(&v->fs, &file);
    int closed = lfs_file_close(&v->fs, &file);
    if (!result) result = closed;
    volatile unsigned char *wipe = cache;
    for (unsigned i = 0; i < sizeof(cache); ++i) wipe[i] = 0;
    /* littlefs atomically replaces the committed name. A failed write never
     * removes the old settings; both old and new files stay kernel-private. */
    if (!result) {
        result = lfs_rename(&v->fs, pending_paths[key], setting_paths[key]);
        if (!result) {
            forget_file(v, pending_paths[key]);
            forget_file(v, setting_paths[key]);
        }
    }
    return result;
}

int32_t fs_settings_write(enum fs_setting key, const void *data, unsigned size) {
    if ((unsigned)key >= FS_SETTING_COUNT) return USER_EINVAL;
    struct volume *v = &volumes[DATA];
    if (!v->mounted) return USER_ENODEV;
    if (!data || !size || size > 1024) return USER_EINVAL;
    int result = write_setting(v, key, data, size);
    if (result == LFS_ERR_NOSPC) {
        remove_entry(v, pending_paths[key]);
        if (!remove_entry(v, reserve_path)) result = write_setting(v, key, data, size);
    }
    if (result) remove_entry(v, pending_paths[key]);
    ensure_reserve(v);
    if (!result && sync_blocks(&v->config)) result = LFS_ERR_IO;
    return result ? USER_EIO : 0;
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
        if (!n->lost && (h->flags & USER_FILE_WRITE)) userdata_app_changed(n->path);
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
        dir->used = false;
        dir->lost = false;
        dir->path[0] = 0;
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
        vm_cpu_free(s->pool, POOL_PAGES);
        s->pool = 0;
    }
}

/* A process's memory, or with no vm the kernel's own: the file server's
 * calls (kernel/net/file_server.c). */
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

static int path_from_user(struct vm_space *vm, char *path, user_ptr address, uint32_t length) {
    if (!length || length > USER_PATH_MAX) return USER_EINVAL;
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
    return strlen(path) >= length && !memcmp(path, name, length) && (!path[length] || path[length] == '/');
}

/* Split /apps/<id>[/...] at the project boundary. The suffix includes
 * its leading slash, or is empty for the project directory itself. */
static const char *project(const char *path, char id[APP_ID_MAX + 1]) {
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
    const char *part = project(path, id);
    return part && (under(part, "/src", 4) || under(part, "/data", 5));
}

/* Shell can work with any file on the data partition, including a
 * project's program and launcher. Keep FTP writes out of executable paths. */
static bool can_change(const struct fs_space *s, const char *path) {
    if (s->view == FS_SHELL) return true;
    if (s->view != FS_SERVER) return false;
    char id[APP_ID_MAX + 1];
    const char *part = project(path, id);
    return part && *part && strchr(part + 1, '/') && fs_volume_path(path);
}

/* Zero is the browser's session root. Each /tmp is a separate tree, so
 * no path from another process or the file server can ever reach it. */
static unsigned ram_root(const struct fs_space *s, const char *path) {
    return under(path, "/tmp", 4) ? s->tmp : s->scratch;
}

static struct volume *volume_for(struct fs_space *s, const char *path,
                                 char relative[INTERNAL_PATH]) {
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

static struct inode *open_inode(struct fs_space *s, struct volume *v, const char *relative) {
    for (unsigned i = 0; i < USER_FILE_HANDLE_MAX; ++i) {
        struct inode *n = &s->pool->inodes[i];
        if (n->volume == v && !n->lost && !strcmp(n->path, relative)) return n;
    }
    return 0;
}

/* A file another process committed to (littlefs marks it "dusty"), reopened
 * so that it reads the new contents and stops holding the old blocks. */
static bool reopen(struct volume *v, struct inode *n, const char *relative) {
    lfs_file_close(&v->fs, &n->file);
    if (!lfs_file_opencfg(&v->fs, &n->file, relative, LFS_O_RDWR, &n->config)) return true;
    n->lost = true;
    n->path[0] = 0;
    return false;
}

/* Each process has its own littlefs file for a path, which keeps the contents
 * it opened. So the lock hands contents over: releasing commits the holder's
 * writes and reopens the other processes' files, which would otherwise each
 * keep a whole old copy, and taking reopens the taker's file if another
 * process committed to it since, for all its descriptors. On the temporary
 * volume, a node is shared only within its own RAM directory tree. */
static int32_t file_lock(struct fs_space *s, const char *path, uint32_t take) {
    if (take > 1) return USER_EINVAL;
    char relative[INTERNAL_PATH];
    struct volume *v = volume_for(s, path, relative);
    if (!v || !v->mounted) return USER_EINVAL;
    struct file_lock *unused = 0;
    unsigned held = 0;
    for (unsigned i = 0; i < FILE_LOCKS; ++i) {
        struct file_lock *l = &file_locks[i];
        if (!l->holder) {
            if (!unused) unused = l;
            continue;
        }
        held += l->holder == s;
        if (l->volume != v || l->root != ram_root(s, path) || strcmp(l->path, relative)) continue;
        if (l->holder != s) return take ? USER_EBUSY : USER_EINVAL;
        if (take) return 0;
        l->holder = 0;
        if (in_ram(v)) return 0;
        struct inode *n = open_inode(s, v, relative);
        int result = n ? sync_inode(n) : 0;
        for (struct fs_pool *p = pools; p; p = p->next)
            for (unsigned j = 0; j < USER_FILE_HANDLE_MAX; ++j) {
                struct inode *other = &p->inodes[j];
                if (other->volume == v && !other->lost && (other->file.flags & LFS_F_DUSTY) &&
                    !strcmp(other->path, relative))
                    (void)reopen(v, other, relative);
            }
        return result;
    }
    if (!take) return USER_EINVAL;
    if (!unused || held >= PROCESS_FILE_LOCKS) return USER_EAGAIN;
    struct inode *n = in_ram(v) ? 0 : open_inode(s, v, relative);
    if (n && (n->file.flags & LFS_F_DUSTY) && !reopen(v, n, relative)) return USER_EIO;
    unused->holder = s;
    unused->root = ram_root(s, path);
    unused->volume = v;
    strcpy(unused->path, relative);
    return 0;
}

/* Firmware, network provisioning and board calibration are kernel-only.
 * These bundle pages are supervisor mappings; hide all corresponding paths
 * from file opens, stat and directory enumeration as well, but for Shell,
 * whose reads the kernel copies like any other. */
static bool hidden_from(const struct fs_space *s, const char *path) {
    return s->view == FS_SERVER && under(path, "/data/settings", 14);
}

static bool private_resource(const struct fs_space *s, const char *path) {
    if (s->view == FS_SHELL) return false;
    size_t n = strlen(path);
    return !strcmp(path, "/system") || (n >= 8 && !memcmp(path, "/system/", 8)) ||
           !strcmp(path, "/firmware") || (n >= 10 && !memcmp(path, "/firmware/", 10));
}

static const struct runtime_file *public_file(const struct fs_space *s, const char *path) {
    return private_resource(s, path) ? 0 : runtime_file_find(path);
}

static bool resource_dir(const struct fs_space *s, const char *path) {
    if (private_resource(s, path)) return false;
    if (!strcmp(path, "/")) return true;
    size_t n = strlen(path);
    for (unsigned i = 0; i < runtime_files_count(); ++i) {
        const char *name = runtime_file_at(i)->name;
        if (private_resource(s, name)) continue;
        if (strlen(name) > n && !memcmp(name, path, n) && name[n] == '/') return true;
    }
    return false;
}

static int path_info(struct fs_space *s, const char *path, struct user_path_info *info) {
    char relative[INTERNAL_PATH];
    struct volume *v = volume_for(s, path, relative);
    if (v && in_ram(v)) {
        struct ramfs_entry entry;
        int err = ramfs_stat(ram_root(s, path), relative, &entry);
        if (err) return err;
        *info = (struct user_path_info){
            entry.type == RAMFS_DIR ? USER_PATH_DIRECTORY : USER_PATH_FILE, entry.size};
        return 0;
    }
    if (v) {
        if (!v->mounted) return USER_ENODEV;
        /* littlefs commits directory metadata at sync; stat must also see a
           dirty file still held by this process through another descriptor. */
        for (unsigned i = 0; i < USER_FILE_HANDLE_MAX; ++i) {
            struct inode *node = &s->pool->inodes[i];
            if (node->refs && node->volume == v && !strcmp(node->path, relative)) {
                lfs_soff_t size = lfs_file_size(&v->fs, &node->file);
                if (size < 0) return size;
                *info = (struct user_path_info){USER_PATH_FILE, (uint32_t)size};
                return 0;
            }
        }
        struct lfs_info result;
        int err = lfs_stat(&v->fs, relative, &result);
        if (err) return err;
        *info = (struct user_path_info){
            result.type == LFS_TYPE_DIR ? USER_PATH_DIRECTORY : USER_PATH_FILE, result.size};
        return 0;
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
    if ((flags & ~63u) || !(flags & (USER_FILE_READ | USER_FILE_WRITE)) ||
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
            unsigned i = 0;
            while (i < USER_FILE_HANDLE_MAX && s->pool->directories[i].used) ++i;
            if (i == USER_FILE_HANDLE_MAX) return USER_EMFILE;
            struct directory *dir = &s->pool->directories[i];
            int err = in_ram(v) ? ramfs_open_dir(ram_root(s, path), relative, &dir->node)
                                : lfs_dir_open(&v->fs, &dir->dir, relative);
            if (err) return err;
            dir->position = 0;
            dir->used = true;
            dir->lost = false;
            dir->volume = v;
            if (in_ram(v)) dir->path[0] = 0;
            else strcpy(dir->path, relative);
            h->kind = DISK_DIR;
            h->object = dir;
            strcpy(h->path, path);
        } else if (in_ram(v)) {
            unsigned node;
            int err = ramfs_open(ram_root(s, path), relative,
                                 ((flags & USER_FILE_CREATE) ? RAMFS_CREATE : 0) |
                                     ((flags & USER_FILE_EXCLUSIVE) ? RAMFS_EXCLUSIVE : 0) |
                                     ((flags & USER_FILE_TRUNCATE) ? RAMFS_TRUNCATE : 0),
                                 &node);
            if (err) return err;
            struct inode *n = 0, *unused = 0, *inodes = s->pool->inodes;
            for (unsigned i = 0; i < USER_FILE_HANDLE_MAX && !n; ++i) {
                if (inodes[i].volume == v && inodes[i].node == node) n = &inodes[i];
                else if (!inodes[i].volume && !unused) unused = &inodes[i];
            }
            if (n) ramfs_release(node); /* the inode holds the node already */
            else if (unused) {
                n = unused;
                *n = (struct inode){.volume = v, .node = node};
            } else {
                ramfs_release(node);
                return USER_EMFILE;
            }
            ++n->refs;
            h->kind = DISK_FILE;
            h->object = n;
        } else {
            struct inode *n = 0, *inodes = s->pool->inodes;
            for (unsigned i = 0; i < USER_FILE_HANDLE_MAX; ++i)
                if (inodes[i].volume == v && !strcmp(inodes[i].path, relative)) n = &inodes[i];
            if (n) {
                if ((flags & (USER_FILE_CREATE | USER_FILE_EXCLUSIVE)) ==
                    (USER_FILE_CREATE | USER_FILE_EXCLUSIVE))
                    return USER_EEXIST;
                if (flags & USER_FILE_TRUNCATE) {
                    int err = lfs_file_truncate(&v->fs, &n->file, 0);
                    if (err) return err;
                }
            } else {
                for (unsigned i = 0; i < USER_FILE_HANDLE_MAX; ++i)
                    if (!inodes[i].volume) {
                        n = &inodes[i];
                        break;
                    }
                if (!n) return USER_EMFILE;
                unsigned char *cache = vm_cpu_alloc(1);
                if (!cache) return USER_ENOMEM;
                *n = (struct inode){.volume = v, .cache = cache};
                n->config.buffer = n->cache;
                int options = (fs_volume_path(path) || can_change(s, path) ? LFS_O_RDWR : LFS_O_RDONLY) |
                              ((flags & USER_FILE_CREATE) ? LFS_O_CREAT : 0) |
                              ((flags & USER_FILE_EXCLUSIVE) ? LFS_O_EXCL : 0) |
                              ((flags & USER_FILE_TRUNCATE) ? LFS_O_TRUNC : 0);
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
    else if (h->kind == DISK_FILE && in_ram(((struct inode *)h->object)->volume))
        *info =
            (struct user_path_info){USER_PATH_FILE, ramfs_size(((struct inode *)h->object)->node)};
    else if (h->kind == DISK_FILE) {
        struct inode *n = h->object;
        if (n->lost) return USER_EIO;
        lfs_soff_t size = lfs_file_size(&n->volume->fs, &n->file);
        if (size < 0) return size;
        *info = (struct user_path_info){USER_PATH_FILE, (uint32_t)size};
    } else *info = (struct user_path_info){USER_PATH_DIRECTORY, 0};
    return 0;
}

static bool child_name(const struct fs_space *s, const char *parent, unsigned index,
                       struct user_file_entry *entry) {
    const struct runtime_file *f = runtime_file_at(index);
    if (!f || private_resource(s, f->name)) return false;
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
        struct ramfs_entry found;
        int result = ramfs_read_dir(dir->node, &dir->position, &found);
        if (result <= 0) return result;
        *entry = (struct user_file_entry){
            found.type == RAMFS_DIR ? USER_PATH_DIRECTORY : USER_PATH_FILE, found.size, {0}};
        strcpy(entry->name, found.name);
        return 1;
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
            if (s->view == FS_SERVER && !strcmp(h->path, "/data") && !strcmp(info.name, "settings"))
                continue;
            break;
        }
        if (err <= 0) return err;
        *entry = (struct user_file_entry){
            info.type == LFS_TYPE_DIR ? USER_PATH_DIRECTORY : USER_PATH_FILE, info.size, {0}};
        strcpy(entry->name, info.name);
        return 1;
    }
    if (h->kind != RESOURCE_DIR) return USER_ENOTDIR;
    bool root = !strcmp(h->path, "/");
    const char *names[3] = {"data"};
    unsigned mounts = 1;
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

static int path_operation(struct fs_space *s, uint32_t number, const char *path,
                          const char *other) {
    char relative[INTERNAL_PATH], new_relative[INTERNAL_PATH];
    struct volume *v = volume_for(s, path, relative);
    if (!v) return USER_EROFS;
    if (!v->mounted) return USER_ENODEV;
    if (!strcmp(path, "/data") || !strcmp(path, "/apps") || (in_ram(v) && !strcmp(relative, "/"))) return USER_EBUSY;
    if (in_ram(v) && number != SYS_PATH_RENAME) {
        unsigned root = ram_root(s, path);
        return number == SYS_PATH_MKDIR ? ramfs_mkdir(root, relative) : ramfs_remove(root, relative);
    }
    if (number == SYS_PATH_MKDIR) return lfs_mkdir(&v->fs, relative);
    if (number == SYS_PATH_REMOVE) return remove_entry(v, relative);
    struct volume *new_volume = volume_for(s, other, new_relative);
    if (new_volume != v) return USER_EXDEV;
    if (in_ram(v)) {
        unsigned root = ram_root(s, path);
        if (root != ram_root(s, other)) return USER_EXDEV;
        size_t old_length = strlen(relative), new_length = strlen(new_relative);
        for (unsigned i = 0; i < FILE_LOCKS; ++i) {
            struct file_lock *l = &file_locks[i];
            if (l->holder && l->volume == v && l->root == root &&
                !memcmp(l->path, relative, old_length) &&
                (!l->path[old_length] || l->path[old_length] == '/')) {
                if (new_length + strlen(l->path + old_length) >= INTERNAL_PATH)
                    return USER_ENAMETOOLONG;
                if (strcmp(relative, new_relative)) {
                    char updated[INTERNAL_PATH];
                    strcpy(updated, new_relative);
                    strcpy(updated + new_length, l->path + old_length);
                    for (unsigned j = 0; j < FILE_LOCKS; ++j)
                        if (j != i && file_locks[j].holder && file_locks[j].volume == v &&
                            file_locks[j].root == root && !strcmp(file_locks[j].path, updated))
                            return USER_EBUSY;
                }
            }
        }
        int err = ramfs_rename(root, relative, new_relative);
        if (!err && strcmp(relative, new_relative))
            for (unsigned i = 0; i < FILE_LOCKS; ++i) {
                struct file_lock *l = &file_locks[i];
                if (l->holder && l->volume == v && l->root == root &&
                    !memcmp(l->path, relative, old_length) &&
                    (!l->path[old_length] || l->path[old_length] == '/')) {
                    char updated[INTERNAL_PATH];
                    strcpy(updated, new_relative);
                    strcpy(updated + new_length, l->path + old_length);
                    strcpy(l->path, updated);
                }
            }
        return err;
    }
    if (!strcmp(other, "/data") || !strcmp(other, "/apps")) return USER_EBUSY;
    /* Update every open inode, directory and lock name only after a successful atomic rename. */
    size_t old_length = strlen(relative), new_length = strlen(new_relative);
    /* littlefs would detach a directory moved below itself, losing the whole
     * subtree and leaking its blocks permanently. Paths are canonical here. */
    if (new_length > old_length && !memcmp(new_relative, relative, old_length) &&
        new_relative[old_length] == '/')
        return USER_EINVAL;
    /* Every process's open files, directories and locks, since pages share the browser profile. */
    for (struct fs_pool *p = pools; p; p = p->next) {
        for (unsigned i = 0; i < USER_FILE_HANDLE_MAX; ++i) {
            struct inode *n = &p->inodes[i];
            if (n->volume == v && !memcmp(n->path, relative, old_length) &&
                (!n->path[old_length] || n->path[old_length] == '/') &&
                new_length + strlen(n->path + old_length) >= INTERNAL_PATH)
                return USER_ENAMETOOLONG;
        }
        for (unsigned i = 0; i < USER_FILE_HANDLE_MAX; ++i) {
            struct directory *d = &p->directories[i];
            if (d->used && d->volume == v && !d->lost &&
                !memcmp(d->path, relative, old_length) &&
                (!d->path[old_length] || d->path[old_length] == '/') &&
                new_length + strlen(d->path + old_length) >= INTERNAL_PATH)
                return USER_ENAMETOOLONG;
        }
    }
    for (unsigned i = 0; i < FILE_LOCKS; ++i) {
        struct file_lock *l = &file_locks[i];
        if (l->holder && l->volume == v && !memcmp(l->path, relative, old_length) &&
            (!l->path[old_length] || l->path[old_length] == '/')) {
            if (new_length + strlen(l->path + old_length) >= INTERNAL_PATH)
                return USER_ENAMETOOLONG;
            if (strcmp(relative, new_relative)) {
                char updated[INTERNAL_PATH];
                strcpy(updated, new_relative);
                strcpy(updated + new_length, l->path + old_length);
                for (unsigned j = 0; j < FILE_LOCKS; ++j)
                    if (j != i && file_locks[j].holder && file_locks[j].volume == v &&
                        !strcmp(file_locks[j].path, updated))
                        return USER_EBUSY;
            }
        }
    }
    /* Publish dirty inline data before moving its directory entry. Otherwise
     * a later file close can commit the pre-rename entry and lose the write. */
    for (struct fs_pool *p = pools; p; p = p->next)
        for (unsigned i = 0; i < USER_FILE_HANDLE_MAX; ++i) {
            struct inode *n = &p->inodes[i];
            if (n->refs && n->volume == v && !n->lost &&
                ((!memcmp(n->path, relative, old_length) &&
                  (!n->path[old_length] || n->path[old_length] == '/')) ||
                 !strcmp(n->path, new_relative))) {
                int result = sync_inode(n);
                if (result) return result;
            }
        }
    int err = lfs_rename(&v->fs, relative, new_relative);
    if (!err && strcmp(relative, new_relative))
        forget_file(v, new_relative); /* the replaced file or empty directory */
    if (!err && strcmp(relative, new_relative)) {
        for (struct fs_pool *p = pools; p; p = p->next) {
            for (unsigned i = 0; i < USER_FILE_HANDLE_MAX; ++i)
                if (p->inodes[i].volume == v && !p->inodes[i].lost) {
                    struct inode *n = &p->inodes[i];
                    char *name = n->path;
                    if (!memcmp(name, relative, old_length) &&
                        (!name[old_length] || name[old_length] == '/')) {
                        bool moved = !name[old_length];
                        char updated[INTERNAL_PATH];
                        strcpy(updated, new_relative);
                        strcpy(updated + new_length, name + old_length);
                        strcpy(name, updated);
                        /* littlefs detaches an open file whose own entry moves, so later
                         * writes and syncs would silently persist nothing. Its data was
                         * synced above: reopen it under the new name. Files inside a
                         * renamed directory keep valid handles. */
                        if (moved) {
                            lfs_file_close(&v->fs, &n->file);
                            if (lfs_file_opencfg(&v->fs, &n->file, name, LFS_O_RDWR, &n->config)) {
                                n->lost = true;
                                name[0] = 0;
                            }
                        }
                    }
                }
            for (unsigned i = 0; i < USER_FILE_HANDLE_MAX; ++i) {
                struct directory *d = &p->directories[i];
                if (d->used && d->volume == v && !d->lost &&
                    !memcmp(d->path, relative, old_length) &&
                    (!d->path[old_length] || d->path[old_length] == '/')) {
                    char updated[INTERNAL_PATH];
                    strcpy(updated, new_relative);
                    strcpy(updated + new_length, d->path + old_length);
                    strcpy(d->path, updated);
                }
            }
        }
        for (unsigned i = 0; i < FILE_LOCKS; ++i) {
            struct file_lock *l = &file_locks[i];
            if (l->holder && l->volume == v && !memcmp(l->path, relative, old_length) &&
                (!l->path[old_length] || l->path[old_length] == '/')) {
                char updated[INTERNAL_PATH];
                strcpy(updated, new_relative);
                strcpy(updated + new_length, l->path + old_length);
                strcpy(l->path, updated);
            }
        }
    }
    return err;
}

static int32_t call(struct fs_space *s, struct vm_space *vm, uint32_t number, user_ptr a,
                    user_ptr b, user_ptr c, user_ptr d) {
    char path[USER_PATH_MAX + 1], other[USER_PATH_MAX + 1];
    if (number == SYS_FILE_OPEN || number == SYS_PATH_MKDIR || number == SYS_PATH_REMOVE ||
        number == SYS_PATH_RENAME || number == SYS_PATH_INFO || number == SYS_VOLUME_INFO ||
        number == SYS_PATH_LOCK) {
        if (b > USER_PATH_MAX) return USER_ENAMETOOLONG;
        int err = path_from_user(vm, path, a, (uint32_t)b);
        if (err) return err;
        bool modifying = (number == SYS_FILE_OPEN && (c & ~(USER_FILE_READ | USER_FILE_DIRECTORY))) ||
                         number == SYS_PATH_MKDIR || number == SYS_PATH_REMOVE ||
                         number == SYS_PATH_RENAME || number == SYS_PATH_LOCK;
        if (under(path, "/apps", 5) && modifying && !can_change(s, path)) return USER_EROFS;
        if (hidden_from(s, path)) return modifying ? USER_EROFS : USER_ENOENT;
        if (number == SYS_FILE_OPEN) {
            if (c > 63u) return USER_EINVAL;
            return open_file(s, path, (uint32_t)c);
        }
        if (number == SYS_PATH_LOCK) {
            if (c > 1u) return USER_EINVAL;
            return file_lock(s, path, (uint32_t)c);
        }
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
            if (d > USER_PATH_MAX) return USER_ENAMETOOLONG;
            err = path_from_user(vm, other, c, (uint32_t)d);
            if (err) return err;
            if (under(other, "/apps", 5) && !can_change(s, other))
                return USER_EROFS;
            if (s->view == FS_SERVER && under(other, "/data/settings", 14))
                return USER_EROFS;
        }
        err = path_operation(s, number, path, other);
        if (!err && full_view(s)) {
            userdata_app_changed(path);
            if (number == SYS_PATH_RENAME) userdata_app_changed(other);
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
            if (ram) return ramfs_truncate(n->node, (uint32_t)b);
            return lfs_file_truncate(&n->volume->fs, &n->file, (lfs_off_t)b);
        case SYS_FILE_SYNC:
            if (!n || ram) return 0;
            err = sync_inode(n);
            if (!err && (h->flags & USER_FILE_WRITE)) userdata_app_changed(n->path);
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
