#ifndef SOS2_RAMFS_H
#define SOS2_RAMFS_H
#include "platform.h"
#include "user_abi.h"

/* The temporary volume's file system (kernel/storage/ramfs.c): files and
 * directories in a region of RAM, written in place. littlefs, which the data
 * volume keeps, rewrites a file from its first changed byte to its end, so
 * every SQLite commit to the browser's working database, whose first page
 * always changes, rewrote all of it. Paths are absolute and canonical; errors
 * are sdk/include/user_abi.h's. Nodes are counted while open: a removed or
 * replaced file stays readable and writable through them until the last is
 * released. Only the service worker calls it. */
#define RAMFS_FILE_MAX (32u * 1024 * 1024)

/* An empty root over bytes of memory, a multiple of 4096 from a page boundary. */
bool ramfs_init(void *memory, size_t bytes);
/* Root zero holds the live browser database. A private root has no
 * directory entry anywhere. Destroy it after closing all its handles. */
unsigned ramfs_private_root(void); /* zero on exhaustion */
void ramfs_destroy_root(unsigned root);
/* A file opened with USER_FILE_* flags and counted until released. */
int ramfs_open(unsigned root, const char *path, unsigned flags, unsigned *node);
int ramfs_open_dir(unsigned root, const char *path, unsigned *node);
void ramfs_release(unsigned node);
uint32_t ramfs_size(unsigned node);
/* For a file's node only. Bytes read (0 at the end) or written, at least one
 * and within RAMFS_FILE_MAX, as a new size is; a write needing more pages than
 * are free writes nothing. Unwritten ranges read as zeros. */
int ramfs_read(unsigned node, uint32_t offset, void *out, uint32_t size);
int ramfs_write(unsigned node, uint32_t offset, const void *data, uint32_t size);
void ramfs_truncate(unsigned node, uint32_t size);
/* The entry at *position (0 at the start), which it then advances: 1, or
 * 0 after the last. One linked while a listing runs may be left out of it. */
int ramfs_read_dir(unsigned node, uint64_t *position, struct user_file_entry *);
int ramfs_stat(unsigned root, const char *path, struct user_path_info *);
int ramfs_mkdir(unsigned root, const char *path);
/* A file or an empty directory. */
int ramfs_remove(unsigned root, const char *path);
/* As littlefs renames: a file replaces a file, a directory an empty one. */
int ramfs_rename(unsigned root, const char *from, const char *to);
/* Pages files and their indexes may use: all, and those free. */
uint32_t ramfs_pages(void);
uint32_t ramfs_free_pages(void);
#endif
