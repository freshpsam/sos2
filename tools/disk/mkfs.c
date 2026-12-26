#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "lfs.h"

/* Creates a NEW regular image holding one littlefs volume with the SOS2
 * layout, including the marker and the apps and data roots. Refuse to replace
 * an existing image or device. */
static int read_blocks(const struct lfs_config *c, lfs_block_t block, lfs_off_t off, void *data,
                       lfs_size_t size) {
    ssize_t n = pread(*(int *)c->context, data, size, (off_t)block * 4096 + off);
    return n == (ssize_t)size ? 0 : LFS_ERR_IO;
}

static int write_blocks(const struct lfs_config *c, lfs_block_t block, lfs_off_t off,
                        const void *data, lfs_size_t size) {
    ssize_t n = pwrite(*(int *)c->context, data, size, (off_t)block * 4096 + off);
    return n == (ssize_t)size ? 0 : LFS_ERR_IO;
}

static int erase_blocks(const struct lfs_config *c, lfs_block_t block) {
    (void)c;
    (void)block;
    return 0;
}

static int sync_blocks(const struct lfs_config *c) {
    return fsync(*(int *)c->context) ? LFS_ERR_IO : 0;
}

int main(int argc, char **argv) {
    if (argc != 4 || strcmp(argv[1], "--userdata")) {
        fprintf(stderr, "usage: mkfs --userdata NEW_IMAGE SIZE_MIB\n");
        return 2;
    }
    const char *image = argv[2];
    char *end;
    unsigned long mib = strtoul(argv[3], &end, 10);
    if (argv[3][0] < '0' || argv[3][0] > '9' || *end || mib < 2 || mib > USERDATA_MAX_MIB) {
        fprintf(stderr, "invalid size\n");
        return 2;
    }
    int file = open(image, O_RDWR | O_CREAT | O_EXCL, 0666);
    if (file < 0) {
        perror("create new image (existing files are never replaced)");
        return 1;
    }
    off_t bytes = (off_t)mib * 1024 * 1024;
    bool ok = ftruncate(file, bytes) == 0;
    unsigned char read_cache[512], write_cache[512], lookahead[128];
    lfs_t fs;
    struct lfs_config config = {.context = &file,
                                .read = read_blocks,
                                .prog = write_blocks,
                                .erase = erase_blocks,
                                .sync = sync_blocks,
                                .read_size = 512,
                                .prog_size = 512,
                                .block_size = 4096,
                                .block_count = bytes / 4096,
                                .file_max = USERDATA_FILE_MAX,
                                .block_cycles = -1,
                                .cache_size = 512,
                                .lookahead_size = 128,
                                .read_buffer = read_cache,
                                .prog_buffer = write_cache,
                                .lookahead_buffer = lookahead};
    if (ok) ok = lfs_format(&fs, &config) == 0 && lfs_mount(&fs, &config) == 0;
    if (ok) {
        ok = !lfs_mkdir(&fs, "/apps") && !lfs_mkdir(&fs, "/data") &&
             !lfs_mkdir(&fs, "/data/settings") &&
             !lfs_setattr(&fs, "/", USERDATA_LAYOUT_ATTR, USERDATA_LAYOUT, USERDATA_LAYOUT_BYTES);
        const char *programs[] = {SYSTEM_PROGRAM_DIRS};
        for (unsigned i = 0; ok && i < sizeof(programs) / sizeof(*programs); ++i) {
            char path[32];
            snprintf(path, sizeof(path), "/data/%s", programs[i]);
            ok = !lfs_mkdir(&fs, path);
        }
        if (lfs_unmount(&fs)) ok = false;
    }
    if (close(file)) ok = false;
    if (!ok) {
        unlink(image);
        fprintf(stderr, "format failed\n");
        return 1;
    }
    printf("Created %s: %lu MiB, one native littlefs volume\n", image, mib);
    return 0;
}
