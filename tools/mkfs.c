#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include "lfs.h"

/* Creates a NEW regular image holding one littlefs volume with the SOS2
 * layout, including the marker and the apps and data roots. Refuse to replace an existing image or device. */
static int read_blocks(const struct lfs_config *c, lfs_block_t block, lfs_off_t off, void *data,
                       lfs_size_t size) {
    FILE *file = c->context;
    if (block >= c->block_count || off > 4096 || size > 4096 - off ||
        fseeko(file, (off_t)block * 4096 + off, SEEK_SET))
        return LFS_ERR_IO;
    return fread(data, 1, size, file) == size ? 0 : LFS_ERR_IO;
}

static int write_blocks(const struct lfs_config *c, lfs_block_t block, lfs_off_t off,
                        const void *data, lfs_size_t size) {
    FILE *file = c->context;
    if (block >= c->block_count || off > 4096 || size > 4096 - off ||
        fseeko(file, (off_t)block * 4096 + off, SEEK_SET))
        return LFS_ERR_IO;
    return fwrite(data, 1, size, file) == size ? 0 : LFS_ERR_IO;
}

static int erase_blocks(const struct lfs_config *c, lfs_block_t block) {
    return block < c->block_count ? 0 : LFS_ERR_IO;
}

static int sync_blocks(const struct lfs_config *c) {
    FILE *file = c->context;
    return fflush(file) || fsync(fileno(file)) ? LFS_ERR_IO : 0;
}

int main(int argc, char **argv) {
    if (argc != 4 || strcmp(argv[1], "--userdata")) {
        fprintf(stderr, "usage: mkfs --userdata NEW_IMAGE SIZE_MIB\n");
        return 2;
    }
    const char *image = argv[2];
    if (argv[3][0] < '0' || argv[3][0] > '9') {
        fprintf(stderr, "invalid size\n");
        return 2;
    }
    errno = 0;
    char *end;
    unsigned long mib = strtoul(argv[3], &end, 10);
    if (errno || *end || mib < 2 || mib > USERDATA_MAX_MIB) {
        fprintf(stderr, "invalid size\n");
        return 2;
    }
    FILE *f = fopen(image, "w+bx");
    if (!f) {
        perror("create new image (existing files are never replaced)");
        return 1;
    }
    off_t bytes = (off_t)mib * 1024 * 1024;
    bool ok = ftruncate(fileno(f), bytes) == 0;
    unsigned char read_cache[512], write_cache[512], lookahead[128];
    lfs_t fs;
    struct lfs_config config = {.context = f,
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
    if (fclose(f)) ok = false;
    if (!ok) {
        unlink(image);
        fprintf(stderr, "format failed\n");
        return 1;
    }
    printf("Created %s: %lu MiB, one native littlefs volume\n", image, mib);
    return 0;
}
