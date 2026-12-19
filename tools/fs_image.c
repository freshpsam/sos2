#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include "apps.h"
#include "lfs.h"
#include "userdata.h"

/* Host-side access to an existing native disk. An exclusive whole-file lock
 * also conflicts with QEMU's byte-range locks: never edit a mounted guest disk. */
struct disk {
    FILE *file;
    lfs_size_t blocks;
};

static int position(const struct lfs_config *c, lfs_block_t block, lfs_off_t off, lfs_size_t size) {
    struct disk *d = c->context;
    return block < d->blocks && off <= 4096 && size <= 4096 - off &&
                   !fseeko(d->file, (off_t)block * 4096 + off, SEEK_SET)
               ? 0
               : LFS_ERR_IO;
}

static int read_blocks(const struct lfs_config *c, lfs_block_t b, lfs_off_t o, void *p,
                       lfs_size_t n) {
    struct disk *d = c->context;
    return position(c, b, o, n) || fread(p, 1, n, d->file) != n ? LFS_ERR_IO : 0;
}

static int write_blocks(const struct lfs_config *c, lfs_block_t b, lfs_off_t o, const void *p,
                        lfs_size_t n) {
    struct disk *d = c->context;
    return position(c, b, o, n) || fwrite(p, 1, n, d->file) != n ? LFS_ERR_IO : 0;
}

static int erase_blocks(const struct lfs_config *c, lfs_block_t b) {
    return b < ((struct disk *)c->context)->blocks ? 0 : LFS_ERR_IO;
}

static int sync_blocks(const struct lfs_config *c) {
    struct disk *d = c->context;
    return fflush(d->file) || fsync(fileno(d->file)) ? LFS_ERR_IO : 0;
}

static bool valid_path(const char *p) {
    size_t n = strlen(p);
    if (n < 2 || n > 122 || p[0] != '/' || p[n - 1] == '/') return false;
    for (const char *at = p + 1; *at;) {
        const char *end = strchr(at, '/');
        size_t len = end ? (size_t)(end - at) : strlen(at);
        if (!len || (len == 1 && at[0] == '.') || (len == 2 && at[0] == '.' && at[1] == '.'))
            return false;
        at += len;
        if (*at) ++at;
    }
    return true;
}

/* The name selects /data/<program> or /apps/<id>/data on disk. */
static bool valid_profile(const char *p) {
    const char *programs[] = {SYSTEM_PROGRAM_DIRS};
    for (unsigned i = 0; i < sizeof(programs) / sizeof(*programs); ++i)
        if (!strcmp(p, programs[i])) return true;
    return !strncmp(p, "apps/", 5) && app_id_valid(p + 5);
}

enum { DISK_PATH = 192 };

static int parents(lfs_t *fs, const char *name) {
    char path[DISK_PATH];
    strcpy(path, name);
    for (char *p = path + 1; *p; ++p)
        if (*p == '/') {
            *p = 0;
            int r = lfs_mkdir(fs, path);
            *p = '/';
            if (r && r != LFS_ERR_EXIST) return r;
        }
    return 0;
}

static int copy_file(lfs_t *fs, const char *operation, const char *path, const char *source) {
    bool reading = !strcmp(operation, "get"), create = !strcmp(operation, "create");
    struct lfs_info info;
    int r = lfs_stat(fs, path, &info);
    if (create && !r) return info.type == LFS_TYPE_REG ? 0 : LFS_ERR_ISDIR;
    if (!reading && !r && info.type == LFS_TYPE_DIR) return LFS_ERR_ISDIR;
    if (r && r != LFS_ERR_NOENT) return r;
    FILE *input = reading ? NULL : fopen(source, "rb");
    if (!reading && !input) return LFS_ERR_IO;
    if (!reading && (r = parents(fs, path))) {
        fclose(input);
        return r;
    }
    char temporary[64];
    snprintf(temporary, sizeof(temporary), "/.sos2-import-%ld", (long)getpid());
    unsigned char cache[512], buffer[65536];
    struct lfs_file_config config = {.buffer = cache};
    lfs_file_t file;
    r = lfs_file_opencfg(fs, &file, reading ? path : temporary,
                         reading ? LFS_O_RDONLY : LFS_O_WRONLY | LFS_O_CREAT | LFS_O_TRUNC, &config);
    if (r) {
        if (input) fclose(input);
        return r;
    }
    if (reading) {
        lfs_ssize_t n;
        while ((n = lfs_file_read(fs, &file, buffer, sizeof(buffer))) > 0)
            if (fwrite(buffer, 1, (size_t)n, stdout) != (size_t)n) {
                r = LFS_ERR_IO;
                break;
            }
        if (n < 0) r = (int)n;
        /* A short final write may still be buffered when the disk fills. */
        else if (fflush(stdout) || ferror(stdout)) r = LFS_ERR_IO;
    } else {
        size_t n;
        while ((n = fread(buffer, 1, sizeof(buffer), input))) {
            lfs_ssize_t written = lfs_file_write(fs, &file, buffer, n);
            if (written != (lfs_ssize_t)n) {
                r = written < 0 ? (int)written : LFS_ERR_IO;
                break;
            }
        }
        if (ferror(input)) r = LFS_ERR_IO;
        if (fclose(input) && !r) r = LFS_ERR_IO;
    }
    int closed = lfs_file_close(fs, &file);
    if (!r) r = closed;
    if (!reading) {
        if (!r) r = lfs_rename(fs, temporary, path);
        if (r) lfs_remove(fs, temporary);
    }
    return r;
}

static bool volume_bounds(FILE *file, off_t *bytes) {
    struct stat st;
    if (fstat(fileno(file), &st) || !S_ISREG(st.st_mode)) return false;
    *bytes = st.st_size;
    return *bytes >= 2 * 1024 * 1024 && *bytes <= (off_t)USERDATA_MAX_MIB * 1024 * 1024 &&
           *bytes % 4096 == 0;
}

static int profile_file(lfs_t *fs, const char *profile, const char *operation, const char *guest,
                        const char *source) {
    if (!valid_path(guest)) return LFS_ERR_INVAL;
    char path[DISK_PATH];
    if (!strncmp(profile, "apps/", 5))
        snprintf(path, sizeof(path), "/%s/data%s", profile, guest);
    else
        snprintf(path, sizeof(path), "/data/%s%s", profile, guest);
    return copy_file(fs, operation, path, source);
}

/* A whole site under one disk lock. Each pair is the guest path, then the
 * host source, NUL-terminated so any host filename can be passed on stdin. */
static int import_files(lfs_t *fs, const char *profile, const char *operation) {
    char *guest = NULL, *source = NULL;
    size_t guest_capacity = 0, source_capacity = 0;
    int result = 0;
    ssize_t length;
    while ((length = getdelim(&guest, &guest_capacity, '\0', stdin)) > 0) {
        if (guest[length - 1]) {
            result = LFS_ERR_INVAL;
            break;
        }
        length = getdelim(&source, &source_capacity, '\0', stdin);
        if (length <= 0 || source[length - 1]) {
            result = LFS_ERR_INVAL;
            break;
        }
        result = profile_file(fs, profile, operation, guest, source);
        if (result) break;
    }
    free(guest);
    free(source);
    return ferror(stdin) ? LFS_ERR_IO : result;
}

int main(int argc, char **argv) {
    bool batch = argc > 1 && !strcmp(argv[1], "--batch");
    if (batch) {
        --argc;
        ++argv;
    }
    bool writing = argc >= 4 && (!strcmp(argv[3], "put") || !strcmp(argv[3], "create"));
    bool reading = argc == 5 && !strcmp(argv[3], "get");
    bool valid = batch ? writing && argc == 4
                       : (reading || (writing && argc == 6)) && valid_path(argv[4]);
    if (!valid) {
        fprintf(stderr, "usage: fs-image IMAGE PROFILE get PATH | put|create PATH HOST_FILE\n"
                        "       fs-image --batch IMAGE PROFILE put|create (NUL-separated path/source pairs on stdin)\n"
                        "PROFILE is browser, shell, update or apps/<id>\n");
        return 2;
    }
    if (!valid_profile(argv[2])) {
        fprintf(stderr, "invalid profile: browser, shell, update or apps/<id>\n");
        return 2;
    }
    struct stat image_st;
    if (stat(argv[1], &image_st)) {
        perror("stat image");
        return 1;
    }
    if (!S_ISREG(image_st.st_mode)) {
        fprintf(stderr, "image must be a regular file\n");
        return 1;
    }
    FILE *f = fopen(argv[1], reading ? "rb" : "r+b");
    if (!f) {
        perror("open image");
        return 1;
    }
    struct flock lock = {.l_type = reading ? F_RDLCK : F_WRLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 0};
    if (fcntl(fileno(f), F_SETLK, &lock)) {
        perror(reading ? "disk is in use for writing; stop QEMU before reading"
                       : "disk is in use; stop QEMU before editing");
        fclose(f);
        return 1;
    }
    if (reading) {
        /* QEMU's file-posix backend holds OFD read locks on its lock bytes
         * rather than F_WRLCK; probe with F_WRLCK to detect a live guest. */
        struct flock probe = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 0};
        if (fcntl(fileno(f), F_GETLK, &probe)) {
            perror("checking disk lock");
            fclose(f);
            return 1;
        }
        if (probe.l_type != F_UNLCK) {
            fprintf(stderr, "disk is in use; stop QEMU before reading\n");
            fclose(f);
            return 1;
        }
    }
    struct disk disk = {.file = f};
    off_t bytes;
    if (!volume_bounds(f, &bytes)) {
        fprintf(stderr, "invalid disk image or data volume\n");
        fclose(f);
        return 1;
    }
    unsigned char rd[512], wr[512], lookahead[128];
    lfs_t fs;
    disk.blocks = bytes / 4096;
    struct lfs_config config = {.context = &disk,
                                .read = read_blocks,
                                .prog = write_blocks,
                                .erase = erase_blocks,
                                .sync = sync_blocks,
                                .read_size = 512,
                                .prog_size = 512,
                                .block_size = 4096,
                                .block_count = 0,
                                .block_cycles = -1,
                                .cache_size = 512,
                                .lookahead_size = 128,
                                .read_buffer = rd,
                                .prog_buffer = wr,
                                .lookahead_buffer = lookahead};
    int r = lfs_mount(&fs, &config);
    if (!r) {
        char marker[USERDATA_LAYOUT_BYTES];
        struct lfs_info info;
        if (lfs_getattr(&fs, "/", USERDATA_LAYOUT_ATTR, marker, sizeof(marker)) != sizeof(marker) ||
            memcmp(marker, USERDATA_LAYOUT, sizeof(marker)) || fs.file_max != USERDATA_FILE_MAX ||
            fs.block_count > disk.blocks || lfs_stat(&fs, "/apps", &info) || info.type != LFS_TYPE_DIR ||
            lfs_stat(&fs, "/data", &info) || info.type != LFS_TYPE_DIR)
            r = LFS_ERR_INVAL;
        if (!r && writing && fs.block_count < disk.blocks) r = lfs_fs_grow(&fs, disk.blocks);
        if (!r) r = batch ? import_files(&fs, argv[2], argv[3])
                  : profile_file(&fs, argv[2], argv[3], argv[4], writing ? argv[5] : NULL);
        int u = lfs_unmount(&fs);
        if (!r) r = u;
    }
    if (!r && !reading) r = sync_blocks(&config);
    if (fclose(f) && !r) r = LFS_ERR_IO;
    if (r)
        fprintf(stderr, "native filesystem operation failed: %d (image is never formatted)\n", r);
    return r ? 1 : 0;
}
