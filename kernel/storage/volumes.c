#include "volumes.h"
#include "fs.h"
#include "platform.h"
#include "ramfs.h"
#include "storage.h"
#include "boot/arguments.h"
#include "boot/runtime_files.h"
#include "memory/page_alloc.h"
#include "process/kernel_io.h"

enum {
    /* The browser keeps its working cookie and storage database here
     * (programs/browser/storage/state.cpp): up to 6 MiB, with its journal and
     * the copies it seeds and saves. */
    TEMP_BYTES = 24 * 1024 * 1024,
    SESSION_BYTES = 32 * 1024 * 1024,
    RESERVE_BYTES = 64 * 1024,
    BLOCKS_CACHED = 256
};

static const char *const system_dirs[] = {SYSTEM_PROGRAM_DIRS};

/* Cached: littlefs reads its caches a byte at a time (CRCs, metadata), which
 * in the kernel's uncached data made every file operation milliseconds long.
 * Only CPU 0 runs the file system. */
struct volume volumes[VOLUMES] CPU_PRIVATE;
static unsigned char read_cache[CACHE] CPU_PRIVATE;
static unsigned char write_cache[CACHE] CPU_PRIVATE;

/* Each lookahead window littlefs fills by traversing the whole volume, every
 * file's block list included: on the eMMC, thousands of sector reads. One of
 * 32768 blocks (128 MiB) makes them rare; 1024 had each database save the
 * browser makes on the Nexus 5 rescan the volume once or twice. */
static unsigned char lookahead[4096] __attribute__((aligned(8))) CPU_PRIVATE;

/* The disk volume's blocks as last read, 1 MiB direct-mapped by number. To
 * find each next block of a file littlefs reads a few words from some ten
 * blocks of its skip list: reading 12 MB took 8,300 commands and 2.6 s on the
 * Nexus 5, before the browser's first request after boot. A write drops the
 * block, so littlefs's check of what it programmed reads the device. */
static unsigned char *block_cache;
static uint32_t cached_block[BLOCKS_CACHED] CPU_PRIVATE; /* + 1 */

static bool session_only;

enum storage { STORAGE_RAM, STORAGE_DISK, STORAGE_INSTALLED };

/* sos2.storage=ram, disk (the default) or installed: the installed system's
 * data volume (storage.h), or a standalone data disk. The installed image
 * shares its resource bundle with the RAM image. */
static enum storage storage_requested(const struct platform_devices *devices) {
    /* Also carry the policy in the immutable boot bundle: loader-added Android
     * arguments can exceed the bounded command-line handoff. Losing that text
     * must never turn a RAM-only image into one that accesses persistent media. */
    const struct runtime_file *policy = runtime_file_find("/system/storage-mode");
    if (policy && (policy->size != 4 || memcmp(runtime_file_data(policy), "RAM1", 4)))
        panic("invalid storage policy");
    size_t n;
    const char *value = boot_argument(devices->bootargs, "sos2.storage=", &n);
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
    return block < v->blocks && off <= BLOCK && size <= BLOCK - off && !(off % 512) &&
           !(size % 512);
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
        return storage_read(SYSTEM_USERDATA, (uint64_t)block * 8 + off / 512, data, size / 512)
                   ? 0
                   : LFS_ERR_IO;
    unsigned slot = block % BLOCKS_CACHED;
    unsigned char *cached = block_cache + (size_t)slot * BLOCK;
    if (cached_block[slot] != block + 1) {
        cached_block[slot] = 0;
        if (!storage_read(SYSTEM_USERDATA, (uint64_t)block * 8, cached, BLOCK / 512))
            return LFS_ERR_IO;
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
    return storage_write(SYSTEM_USERDATA, (uint64_t)block * 8 + off / 512, data, size / 512)
               ? 0
               : LFS_ERR_IO;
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
    return v->memory || storage_sync() ? 0 : LFS_ERR_IO;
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
                                    .lookahead_size = sizeof(lookahead),
                                    .read_buffer = read_cache,
                                    .prog_buffer = write_cache,
                                    .lookahead_buffer = lookahead};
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

lfs_t *fs_userdata(void) { return volumes[DATA].mounted ? &volumes[DATA].fs : 0; }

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

void volumes_init(const struct platform_devices *devices) {
    enum storage mode = storage_requested(devices);
    void *temporary = vm_cpu_alloc(TEMP_BYTES / PAGE_SIZE);
    if (!temporary) panic("not enough memory for temporary storage");
    /* Decide before even probing the controller. A RAM session must also
     * leave an attached, valid SOS2 disk entirely untouched. An installed
     * system's regions are known already (system_update_init). */
    if (mode == STORAGE_DISK) (void)storage_init(devices, false);
    uint64_t sectors = mode == STORAGE_RAM ? 0 : storage_sectors(SYSTEM_USERDATA);
    struct volume *v = &volumes[DATA];
    if (sectors >= 4096 && sectors <= UINT32_MAX && !(sectors % 8)) {
        /* Without the memory, reads go straight to the device. */
        block_cache = vm_cpu_alloc(BLOCKS_CACHED * BLOCK / PAGE_SIZE);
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
        *v = (struct volume){.memory = vm_cpu_alloc(SESSION_BYTES / PAGE_SIZE)};
        if (!v->memory) panic("not enough memory for session storage");
        configure(v, SESSION_BYTES / BLOCK);
        if (lfs_format(&v->fs, &v->config) || lfs_mount(&v->fs, &v->config) ||
            lfs_mkdir(&v->fs, "/apps") || lfs_mkdir(&v->fs, "/data"))
            panic("session filesystem initialization");
        v->mounted = true;
    }
    if (v->mounted) prepare_data(v);
    if (!ramfs_init(temporary, TEMP_BYTES)) panic("temporary filesystem initialization");
    volumes[TEMP].mounted = true;
}

bool fs_persistent_ready(void) { return !session_only && volumes[DATA].mounted; }

bool fs_session_only(void) { return session_only; }

static const char *const setting_paths[FS_SETTING_COUNT] = {
    "/data/settings/wifi", "/data/settings/clock", "/data/settings/battery"};
static const char pending_path[] = "/data/settings/pending";

int32_t fs_settings_read(enum fs_setting key, void *out, unsigned capacity) {
    struct volume *v = &volumes[DATA];
    if (!v->mounted) return USER_ENODEV;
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
    wipe(cache, sizeof(cache));
    return result;
}

static int write_setting(struct volume *v, enum fs_setting key, const void *data, unsigned size) {
    lfs_file_t file;
    unsigned char cache[CACHE];
    struct lfs_file_config config = {.buffer = cache};
    int result = lfs_file_opencfg(&v->fs, &file, pending_path,
                                  LFS_O_WRONLY | LFS_O_CREAT | LFS_O_TRUNC, &config);
    if (result) return result;
    lfs_ssize_t written = lfs_file_write(&v->fs, &file, data, size);
    result = written == (lfs_ssize_t)size ? 0 : written < 0 ? (int)written : LFS_ERR_IO;
    if (!result) result = lfs_file_sync(&v->fs, &file);
    int closed = lfs_file_close(&v->fs, &file);
    if (!result) result = closed;
    wipe(cache, sizeof(cache));
    /* littlefs atomically replaces the committed name. A failed write never
     * removes the old settings; both old and new files stay kernel-private:
     * no process has them open (hidden_from). */
    return result ? result : lfs_rename(&v->fs, pending_path, setting_paths[key]);
}

int32_t fs_settings_write(enum fs_setting key, const void *data, unsigned size) {
    struct volume *v = &volumes[DATA];
    if (!v->mounted) return USER_ENODEV;
    int result = write_setting(v, key, data, size);
    if (result == LFS_ERR_NOSPC) {
        lfs_remove(&v->fs, pending_path);
        if (!lfs_remove(&v->fs, reserve_path)) result = write_setting(v, key, data, size);
    }
    if (result) lfs_remove(&v->fs, pending_path);
    ensure_reserve(v);
    if (!result && sync_blocks(&v->config)) result = LFS_ERR_IO;
    return result ? USER_EIO : 0;
}
