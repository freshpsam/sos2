/* First install from Linux into an explicitly prepared, empty partition.
 * The parent disk is only ever opened read-only. See docs/x64.md. */
#define _FILE_OFFSET_BITS 64
#define _GNU_SOURCE
#include <blkid/blkid.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/magic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include "boot/pc_elf.h"
#include "boot/pc_image.h"
#include "boot_bundle.h"
#include "disk_partition.h"
#include "sha256.h"
#include "userdata.h"
#include "wire.h"

enum { SLOT = PC_SLOT_SECTORS * 512, DATA = 2 * SLOT, SIZE = PC_INSTALL_MIN * 512 };
struct partition {
    dev_t parent;
    uint64_t start, sectors;
};

static uint64_t number(int dir, const char *name) {
    char text[64] = {0};
    int fd = openat(dir, name, O_RDONLY);
    if (fd < 0 || read(fd, text, sizeof(text) - 1) <= 0) err(1, "sysfs %s", name);
    close(fd);
    char *end;
    unsigned long long n = strtoull(text, &end, 0);
    if (!n || *end != '\n') errx(1, "invalid sysfs %s", name);
    return n;
}

static struct partition partition(dev_t dev) {
    char path[128];
    snprintf(path, sizeof(path), "/sys/dev/block/%u:%u", major(dev), minor(dev));
    int dir = open(path, O_DIRECTORY | O_RDONLY);
    if (dir < 0 || faccessat(dir, "partition", F_OK, 0))
        errx(1, "expected a partition on a local disk");
    int file = openat(dir, "../dev", O_RDONLY);
    char id[64] = {0};
    unsigned ma, mi;
    if (file < 0 || read(file, id, sizeof(id) - 1) <= 0 || sscanf(id, "%u:%u", &ma, &mi) != 2)
        errx(1, "cannot identify parent disk");
    close(file);
    struct partition p = {makedev(ma, mi), number(dir, "start"), number(dir, "size")};
    close(dir);
    return p;
}

static bool read_all(int fd, void *data, size_t len) {
    uint8_t *p = data;
    while (len) {
        ssize_t n = read(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) {
            errno = EIO;
            return false;
        }
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static bool pread_all(int fd, void *data, size_t len, off_t off) {
    uint8_t *p = data;
    while (len) {
        ssize_t n = pread(fd, p, len, off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) {
            errno = EIO;
            return false;
        }
        p += n;
        off += n;
        len -= (size_t)n;
    }
    return true;
}

static bool pwrite_all(int fd, const void *data, size_t len, off_t off) {
    const uint8_t *p = data;
    while (len) {
        ssize_t n = pwrite(fd, p, len, off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) {
            errno = ENOSPC;
            return false;
        }
        p += n;
        off += n;
        len -= (size_t)n;
    }
    return true;
}

static bool sector(void *context, uint64_t lba, void *data) {
    return pread_all(*(int *)context, data, 512, (off_t)lba * 512);
}

/* Check the Linux device boundaries against the same tables used by
 * boards/pc/ahci.c. An ESP is required on that same disk. */
static bool layout(int disk, uint64_t sectors, struct partition target, struct partition esp) {
    static const uint8_t esp_type[] = {
        0x28,0x73,0x2a,0xc1,0x1f,0xf8,0xd2,0x11,0xba,0x4b,0x00,0xa0,0xc9,0x3e,0xc9,0x3b};
    uint8_t hdr[512], entries[128 * 128];
    struct disk_partition part;
    if (target.parent != esp.parent || target.start > UINT32_MAX || !sector(&disk, 1, hdr) ||
        !disk_partition_install(sector, &disk, sectors, hdr + 56, target.start, &part) ||
        !pread_all(disk, entries, sizeof(entries), 1024) ||
        crc32_ieee(entries, sizeof(entries)) != le32(hdr + 88))
        return false;
    bool found = false, efi = false;
    for (unsigned i = 0; i < sizeof(entries); i += 128) {
        const uint8_t *p = entries + i;
        uint64_t start = le64(p + 32), length = le64(p + 40) - start + 1;
        if (start == part.start && length == target.sectors) found = true;
        if (!memcmp(p, esp_type, sizeof(esp_type)) && start == esp.start && length == esp.sectors)
            efi = true;
    }
    return found && efi;
}

static void check_disk(struct partition target, struct partition esp) {
    char path[128];
    snprintf(path, sizeof(path), "/sys/dev/block/%u:%u", major(target.parent), minor(target.parent));
    char *sys = realpath(path, NULL);
    char *ata = sys ? strstr(sys, "/ata") : NULL;
    if (!ata) errx(1, "expected a SATA disk");
    *ata = 0;
    int pci = open(sys, O_DIRECTORY | O_RDONLY);
    if (pci < 0 || number(pci, "class") != 0x010601) errx(1, "expected an AHCI controller");
    close(pci);
    free(sys);
    snprintf(path, sizeof(path), "/dev/block/%u:%u", major(target.parent), minor(target.parent));
    int disk = open(path, O_RDONLY);
    struct stat st;
    unsigned logical;
    uint64_t size;
    if (disk < 0 || fstat(disk, &st) || !S_ISBLK(st.st_mode) || st.st_rdev != target.parent ||
        ioctl(disk, BLKSSZGET, &logical) || ioctl(disk, BLKGETSIZE64, &size) || logical != 512)
        errx(1, "expected a readable disk with 512-byte logical sectors");
    if (!layout(disk, size / 512, target, esp))
        errx(1, "check the GPTs, SOS2 type, name, alignment, size and same-disk ESP");
    close(disk);
}

static void check_unused(int target) {
    blkid_probe p = blkid_new_probe();
    if (!p || blkid_probe_set_device(p, target, 0, 0) ||
        blkid_probe_enable_superblocks(p, 1) ||
        blkid_probe_set_superblocks_flags(p, BLKID_SUBLKS_DEFAULT | BLKID_SUBLKS_BADCSUM) ||
        blkid_probe_enable_partitions(p, 1) ||
        blkid_do_safeprobe(p) != 1)
        errx(1, "could not establish that the target has no filesystem or partition table");
    blkid_free_probe(p);
    uint8_t data[8192];
    if (!sector(&target, 0, data) || !memcmp(data, PC_IMAGE_MAGIC, 8) ||
        !pread_all(target, data, 512, SLOT) || !memcmp(data, PC_IMAGE_MAGIC, 8) ||
        !pread_all(target, data, sizeof(data), DATA) ||
        memmem(data, sizeof(data), "littlefs", 8) ||
        memmem(data, sizeof(data), USERDATA_LAYOUT, USERDATA_LAYOUT_BYTES))
        errx(1, "cannot install over existing SOS2 data or unreadable media");
}

static uint8_t *load(int dir, const char *name, off_t min, off_t max, size_t *length) {
    int fd = openat(dir, name, O_RDONLY | O_NOFOLLOW);
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) err(1, "%s", name);
    if (!S_ISREG(st.st_mode) || st.st_size < min || st.st_size > max)
        errx(1, "unexpected size or file type for %s", name);
    uint8_t *bytes = malloc((size_t)st.st_size);
    if (!bytes || !read_all(fd, bytes, (size_t)st.st_size)) err(1, "reading %s", name);
    if (length) *length = (size_t)st.st_size;
    close(fd);
    return bytes;
}

static bool read_mem_elf(const void *source, uint64_t offset, void *out, size_t bytes) {
    memcpy(out, (const uint8_t *)source + offset, bytes);
    return true;
}

static bool valid_efi(const uint8_t *loader, size_t length) {
    if (length < 0x40 || memcmp(loader, "MZ", 2)) return false;
    uint32_t pe = le32(loader + 0x3c);
    if (pe > length || length - pe < 24 + 96) return false;
    if (memcmp(loader + pe, "PE\0\0", 4)) return false;
    if (le16(loader + pe + 4) != 0x8664) return false;
    uint16_t opt_size = le16(loader + pe + 20);
    if (opt_size < 96 || (size_t)opt_size > length - pe - 24) return false;
    if (le16(loader + pe + 24) != 0x020b) return false;
    return le16(loader + pe + 24 + 68) == 10;
}

static bool valid_image(uint8_t *image) {
    struct pc_image_header h;
    memcpy(&h, image, sizeof(h));
    memset(image + offsetof(struct pc_image_header, header_crc), 0, 4);
    uint32_t crc = crc32_ieee(image, PC_IMAGE_HEADER);
    memcpy(image, &h, sizeof(h));
    if (memcmp(h.magic, PC_IMAGE_MAGIC, 8) || h.version != PC_IMAGE_VERSION ||
        h.header_size != PC_IMAGE_HEADER || h.header_crc != crc ||
        memcmp(h.command_line, PC_INSTALL_COMMAND, sizeof(PC_INSTALL_COMMAND)) ||
        h.kernel_offset != PC_IMAGE_HEADER || h.kernel_size < 64 ||
        h.kernel_size > SLOT - PC_IMAGE_HEADER)
        return false;
    uint64_t ramdisk_at = (h.kernel_offset + h.kernel_size + 4095) & ~(uint64_t)4095;
    if (ramdisk_at > SLOT || h.ramdisk_offset != ramdisk_at ||
        h.ramdisk_size <= BOOT_BUNDLE_HEADER || h.ramdisk_size > SLOT - ramdisk_at)
        return false;
    uint64_t image_end = (h.ramdisk_offset + h.ramdisk_size + 4095) & ~(uint64_t)4095;
    struct pc_elf_layout layout;
    if (h.image_size != image_end || h.image_size > SLOT ||
        pc_elf_check(image + h.kernel_offset, h.kernel_size, read_mem_elf, &layout))
        return false;
    const uint8_t *res = image + h.ramdisk_offset;
    return le32(res) == BOOT_BUNDLE_MAGIC && le32(res + 4) == BOOT_BUNDLE_VERSION &&
           le32(res + 8) == BOOT_BUNDLE_HEADER &&
           le32(res + 12) == h.ramdisk_size - BOOT_BUNDLE_HEADER &&
           crc32_ieee(image + h.kernel_offset, h.kernel_size) == h.kernel_crc &&
           crc32_ieee(image + h.ramdisk_offset, h.ramdisk_size) == h.ramdisk_crc &&
           memmem(image + DATA, 8192, USERDATA_LAYOUT, USERDATA_LAYOUT_BYTES);
}

static bool copy_checked(int fd, const uint8_t *source, size_t from, size_t end, bool is_block) {
    static uint8_t verify[1024 * 1024];
    for (size_t at = from; at < end;) {
        size_t n = end - at < sizeof(verify) ? end - at : sizeof(verify);
        if (!pwrite_all(fd, source + at, n, (off_t)at)) {
            warn("writing at %zu", at);
            return false;
        }
        at += n;
    }
    if (fsync(fd)) {
        warn("sync");
        return false;
    }
    if (is_block) {
        if (ioctl(fd, BLKFLSBUF)) {
            warn("flushing block cache");
            return false;
        }
    } else {
        (void)posix_fadvise(fd, (off_t)from, (off_t)(end - from), POSIX_FADV_DONTNEED);
    }
    for (size_t at = from; at < end;) {
        size_t n = end - at < sizeof(verify) ? end - at : sizeof(verify);
        if (!pread_all(fd, verify, n, (off_t)at) || memcmp(source + at, verify, n)) {
            warnx("readback failed at %zu", at);
            return false;
        }
        at += n;
    }
    return true;
}

int main(int argc, char **argv) {
    bool commit = argc == 5 && !strcmp(argv[1], "--write");
    if (commit) ++argv;
    else if (argc != 4) errx(1, "usage: install-pc [--write] IMAGE_DIR NEW_PARTITION MOUNTED_ESP");
    int dir = open(argv[1], O_DIRECTORY | O_RDONLY);
    if (dir < 0) err(1, "%s", argv[1]);
    size_t length;
    uint8_t *loader = load(dir, "SOS2X64.EFI", 512, 1024 * 1024, &length);
    if (!valid_efi(loader, length)) errx(1, "invalid SOS2 loader");
    uint8_t *image = load(dir, "sos2-partition.img", SIZE, SIZE, NULL);
    if (!valid_image(image)) errx(1, "invalid SOS2 image");

    struct stat st;
    if (stat(argv[2], &st) || !S_ISBLK(st.st_mode)) errx(1, "target must be a partition device");
    struct partition part = partition(st.st_rdev);
    dev_t dev = st.st_rdev;
    int target = open(argv[2], (commit ? O_RDWR : O_RDONLY) | O_EXCL);
    if (target < 0) err(1, "opening %s exclusively", argv[2]);
    uint64_t target_size = 0;
    if (fstat(target, &st) || !S_ISBLK(st.st_mode) || st.st_rdev != dev ||
        ioctl(target, BLKGETSIZE64, &target_size) || target_size != part.sectors * 512 ||
        target_size < (uint64_t)SIZE)
        errx(1, "target partition changed or has unexpected size");
    int esp = open(argv[3], O_DIRECTORY | O_RDONLY);
    struct statfs fs;
    if (esp < 0 || fstat(esp, &st) || fstatfs(esp, &fs) || fs.f_type != MSDOS_SUPER_MAGIC)
        errx(1, "expected the mounted FAT EFI system partition");
    dev_t esp_dev = st.st_dev;
    ino_t esp_ino = st.st_ino;
    struct stat parent_st;
    if (fstatat(esp, "..", &parent_st, 0) ||
        (parent_st.st_dev == esp_dev && parent_st.st_ino != esp_ino))
        errx(1, "expected the root of the mounted EFI system partition");
    check_disk(part, partition(esp_dev));
    check_unused(target);
    int efi = openat(esp, "EFI", O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (efi < 0 || fstat(efi, &st) || st.st_dev != esp_dev)
        errx(1, "expected an existing EFI directory on the ESP");
    if (!fstatat(efi, "SOS2", &st, AT_SYMLINK_NOFOLLOW)) errx(1, "refusing to replace EFI/SOS2");
    if (errno != ENOENT) err(1, "checking EFI/SOS2");
    printf("%s, %llu MiB, sector %llu, loader %s/EFI/SOS2/SOS2X64.EFI\n", argv[2],
           (unsigned long long)part.sectors / 2048, (unsigned long long)part.start, argv[3]);
    if (!commit) {
        puts("Checks passed. No changes made. Use --write only for a new empty partition.");
        return 0;
    }
    /* Stage and sync the loader on the ESP first (8.3-safe temporary name) so
     * an unwritable or full ESP never dirties the target partition. Then write
     * the partition body (leaving sector 0 uncommitted), commit sector 0, and
     * publish the loader via atomic rename. */
    if (mkdirat(efi, "SOS2", 0755)) err(1, "creating EFI/SOS2");
    int sos2_dir = openat(efi, "SOS2", O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (sos2_dir < 0 || fstat(sos2_dir, &st) || st.st_dev != esp_dev) {
        int saved = errno;
        if (sos2_dir >= 0) close(sos2_dir);
        unlinkat(efi, "SOS2", AT_REMOVEDIR);
        errno = saved;
        err(1, "opening EFI/SOS2");
    }
    int file = openat(sos2_dir, "SOS2X64.TMP", O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
    if (file < 0) {
        int saved = errno;
        close(sos2_dir);
        unlinkat(efi, "SOS2", AT_REMOVEDIR);
        errno = saved;
        err(1, "creating EFI/SOS2/SOS2X64.TMP");
    }
    if (!copy_checked(file, loader, 0, length, false)) {
        close(file);
        unlinkat(sos2_dir, "SOS2X64.TMP", 0);
        close(sos2_dir);
        unlinkat(efi, "SOS2", AT_REMOVEDIR);
        return 1;
    }
    if (close(file) || syncfs(esp)) {
        int saved = errno;
        unlinkat(sos2_dir, "SOS2X64.TMP", 0);
        close(sos2_dir);
        unlinkat(efi, "SOS2", AT_REMOVEDIR);
        errno = saved;
        err(1, "syncing staged loader");
    }
    if (!copy_checked(target, image, 512, SIZE, true) ||
        !copy_checked(target, image, 0, 512, true)) {
        unlinkat(sos2_dir, "SOS2X64.TMP", 0);
        close(sos2_dir);
        unlinkat(efi, "SOS2", AT_REMOVEDIR);
        return 1;
    }
    int err_finish = 0;
    if (renameat(sos2_dir, "SOS2X64.TMP", sos2_dir, "SOS2X64.EFI")) err_finish = errno;
    if (!err_finish && syncfs(esp)) err_finish = errno;
    if (close(target) && !err_finish) err_finish = errno;
    close(sos2_dir);
    if (err_finish) {
        errno = err_finish;
        err(1, "finishing install");
    }
    puts("Installed and verified. Firmware boot entries and boot order are unchanged.");
    return 0;
}
