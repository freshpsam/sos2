#include "system_update.h"
#include "system_store.h"
#include "board_drivers.h"
#include "page_host.h"
#include "process.h"
#include "boot_bundle.h"
#include "elf_load.h"
#include "fs.h"
#include "runtime_files.h"
#include "kernel_io.h"
#include "sha256.h"
#include "platform.h"
#include "wire.h"
#include "machine.h"
#include <stddef.h>
#ifdef SOS2_BOARD_PC
#include "pc_image.h"
#include "pc_elf.h"
#endif
#if defined(SOS2_BOARD_PC) && defined(__x86_64__)
/* An installed x64 PC tries systems from its staging slot. */
#define PC_TRIALS 1
#include "page_alloc.h"
#include "pc.h"
#include "vm.h"
#endif

/* The formats are in include/system_store.h, written by
 * tools/package_redmi2.py, tools/package_gta7lite.py and
 * tools/package_nexus5.py. A system update is a whole boot image: kernel,
 * device tree and compressed resources. It is staged in the cache partition and checked
 * against its SHA-256 and the shape the device's loader starts (lk2nd on the
 * phone, Samsung's LK on the tablet, the stock bootloader on the Nexus 5);
 * then the boot partition's first sector, which the loader needs to start an
 * image, is cleared, the rest is written and read back, and the first sector
 * is written last. Until it is cleared the old image is untouched; from then
 * until the last write, which continues even if Update closes, an
 * interruption leaves no image to start: the phone falls back to lk2nd's
 * fastboot, the tablet to download mode, the Nexus 5 to its bootloader's
 * fastboot. The SHA-256s guard against damage, not
 * against whoever publishes the files. */
enum {
    ANDROID_PAGE = 2048,
#ifdef SOS2_BOARD_NEXUS5
    KERNEL_ADDRESS = 0x00008000,
    TAGS_ADDRESS = 0x02700000,
#else
    KERNEL_ADDRESS = 0x80008000,
    TAGS_ADDRESS = 0x81e00000,
#endif
    WORK_US = 2000,  /* of eMMC or hashing work before the desktop runs */
    STEP_US = 250000 /* of writing or reading back per FINISH, between progress reports */
};

#ifndef SOS2_DEVICE
#define SOS2_UPDATE_BOARD_ID "qemu"
/* QEMU uses a raw data volume and has no installed system region. */
enum { SYSTEM_BOOT_LIMIT = 32 * 1024 * 1024 - 512 * 1024 };
#endif
static const char board[16] = SOS2_UPDATE_BOARD_ID;
_Static_assert(sizeof(board) == sizeof(((struct user_update_info *)0)->board), "INFO's board");

static struct {
    uint32_t state, owner; /* owner: the receiving process */
    struct system_update_header header;
    struct sha256 hash;
    uint32_t received, total, done;     /* bytes of the file; of the image written or read back */
    char message[64];
} update;

static char release[SYSTEM_RELEASE_MAX + 1];
static bool restart_due; /* an installed system update waits for a restart */
#ifdef PC_TRIALS
/* This start's trial, from sos2.trial=MINUTES,HEADERCRC: its system's
 * header CRC, and when it restarts into the installed system, 0 once kept. */
static struct {
    uint32_t minutes, crc;
    uint64_t deadline;
    bool keeping;
} trial;
#endif
static uint64_t worked_at;
/* The service worker is serialized, so one buffer serves every request. */
static uint32_t scratch[1024], sector[128];
/* The boot image starts at sector zero of the disposable cache partition. */
static uint32_t cache_piece[1024];

static bool can_install(void) {
    return fs_persistent_ready() && system_store_sectors(SYSTEM_BOOT) &&
           system_store_sectors(SYSTEM_CACHE);
}

static bool printable(const char *text, size_t length) {
    for (size_t i = 0; i < length; ++i)
        if (text[i] < ' ' || text[i] > '~') return false;
    return true;
}

/* Let the desktop run between pieces of work on the service worker; a no-op
 * during boot. */
static void work(void) {
    if (time_us() - worked_at < WORK_US) return;
    if (board_drivers.watchdog_feed) board_drivers.watchdog_feed();
    kernel_io_wait();
    worked_at = time_us();
}

/* The next token of a command line at most length bytes long, or 0. */
static const char *token(const char *args, size_t length, size_t *at, size_t *n) {
    while (*at < length && (args[*at] == ' ' || args[*at] == '\t')) ++*at;
    size_t start = *at;
    while (*at < length && args[*at] && args[*at] != ' ' && args[*at] != '\t') ++*at;
    *n = *at - start;
    return *n ? args + start : 0;
}

/* The storage mode as fs.c reads it at boot: one sos2.storage= token, here
 * sos2.storage=installed. */
static bool storage_installed(const char *args, size_t length) {
    static const char prefix[] = "sos2.storage=";
    const size_t skip = sizeof(prefix) - 1;
    bool found = false;
    size_t at = 0, n;
    for (const char *t; (t = token(args, length, &at, &n));) {
        if (n < skip || memcmp(t, prefix, skip)) continue;
        if (found || n != skip + 9 || memcmp(t + skip, "installed", 9)) return false;
        found = true;
    }
    return found;
}

#ifdef PC_TRIALS
/* The loader's sos2.trial=MINUTES,HEADERCRC, the CRC in 8 hex digits. */
static void trial_init(const char *args) {
    size_t n;
    const char *t = boot_argument(args, "sos2.trial=", &n);
    if (!t) return;
    uint32_t minutes = 0, crc = 0;
    size_t i = 0;
    while (i < n && t[i] >= '0' && t[i] <= '9' && minutes <= PC_TRIAL_MINUTES_MAX)
        minutes = minutes * 10 + (uint32_t)(t[i++] - '0');
    if (i == n || t[i++] != ',' || n - i != 8 || !minutes || minutes > PC_TRIAL_MINUTES_MAX)
        return;
    for (; i < n; ++i) {
        char c = t[i];
        unsigned digit = c >= '0' && c <= '9'   ? (unsigned)(c - '0')
                       : c >= 'a' && c <= 'f' ? (unsigned)(c - 'a' + 10)
                                                : 16;
        if (digit == 16) return;
        crc = crc << 4 | digit;
    }
    trial.minutes = minutes;
    trial.crc = crc;
    trial.deadline = time_us() + (uint64_t)minutes * 60000000;
    pc_log("trial: system %08x for %u minutes", crc, minutes);
}
#endif

void system_update_init(const struct platform_devices *d) {
    if (storage_installed(d->bootargs, sizeof(d->bootargs))) (void)system_store_init(d);
    release[0] = 0;
    const struct runtime_file *f = runtime_file_find("/system/release");
    if (f && f->size && f->size <= SYSTEM_RELEASE_MAX && printable(runtime_file_data(f), f->size)) {
        memcpy(release, runtime_file_data(f), f->size);
        release[f->size] = 0;
    }
    update = (__typeof__(update)){0};
#ifdef PC_TRIALS
    pc_log("release: %s", release[0] ? release : "(none)");
    trial = (__typeof__(trial)){0};
    if (system_store_sectors(SYSTEM_CACHE)) trial_init(d->bootargs);
#endif
}

static void say(const char *text) {
    size_t n = strlen(text);
    if (n >= sizeof(update.message)) n = sizeof(update.message) - 1;
    memcpy(update.message, text, n);
    update.message[n] = 0;
}

/* Release what receiving held; the state and message stay. */
static void drop(void) {
    update.owner = 0;
}

/* Read whole sectors of the staged image into the shared cache buffer. */

static const unsigned char *image_piece(uint32_t offset, unsigned sectors) {
    if (!system_store_read(SYSTEM_CACHE, offset / 512, cache_piece, sectors)) return 0;
    return (const unsigned char *)cache_piece;
}

/* The next run of whole sectors to write or read back. */
static unsigned image_sectors(uint32_t offset) {
    uint32_t n = (update.header.boot_size - offset) / 512;
    return n < 8 ? n : 8;
}

/* From the first sector's clearing until the install's end, the boot
 * partition starts nothing. */
static bool boot_open(void) {
    return update.state == USER_UPDATE_WRITING || update.state == USER_UPDATE_CHECKING;
}

static int32_t failure(const char *text, int32_t error) {
    drop();
    update.state = USER_UPDATE_FAILED;
    say(text);
    return error;
}

static const char storage_failed[] = "Storage failed; restart to try again";
#ifdef SOS2_BOARD_PC
static const char boot_failed[] = "System write failed. Keep the SOS2 partition intact and boot Linux.";
#else
static const char boot_failed[] = "Boot image write failed; flash flash-boot.img";
#endif

int32_t system_update_info(struct vm_space *space, user_ptr address) {
    struct user_update_info info = {.state = update.state,
                                    .flags = (can_install() ? USER_UPDATE_INSTALLS : 0) |
                                             (restart_due ? USER_UPDATE_RESTART_DUE : 0)};
#ifdef PC_TRIALS
    if (trial.deadline) info.flags |= USER_UPDATE_TRIAL;
#endif
    if (board_drivers.download_available && board_drivers.download_available())
        info.flags |= USER_UPDATE_DOWNLOAD_MODE;
    if (update.state == USER_UPDATE_RECEIVING) {
        info.done = update.received;
        info.total = update.total;
    } else if (boot_open()) {
        info.done = update.done;
        info.total = update.header.boot_size;
    }
    memcpy(info.release, release, sizeof(release));
    memcpy(info.message, update.message, sizeof(update.message));
    memcpy(info.board, board, sizeof(board));
    return vm_copy_to_user(space, address, &info, sizeof(info)) ? 0 : USER_EFAULT;
}

static bool header_valid(const struct system_update_header *h) {
    const char *end = memchr(h->release, 0, sizeof(h->release));
    size_t length = end ? (size_t)(end - h->release) : 0;
    for (size_t i = length; end && i < sizeof(h->release); ++i)
        if (h->release[i]) return false;
    return crc32_ieee(h, offsetof(struct system_update_header, crc32)) == h->crc32 &&
           !memcmp(h->magic, "SOS2UPDT", 8) && h->version == 2 &&
           h->header_size == SYSTEM_UPDATE_HEADER && !memcmp(h->board, board, sizeof(board)) &&
           length && printable(h->release, length) && h->boot_offset == SYSTEM_UPDATE_HEADER &&
           h->boot_size > ANDROID_PAGE && h->boot_size <= SYSTEM_BOOT_LIMIT &&
           !(h->boot_size % ANDROID_PAGE) && h->total_size == h->boot_offset + h->boot_size;
}

static int32_t begin(uint32_t pid, struct vm_space *space, user_ptr address, uint32_t size) {
    if (!can_install()) return USER_ENODEV;
    if (boot_open() || (update.state == USER_UPDATE_RECEIVING && update.owner != pid))
        return USER_EBUSY;
    drop();
    update.state = USER_UPDATE_IDLE;
    update.message[0] = 0;
    if (size != SYSTEM_UPDATE_HEADER || sizeof(scratch) != SYSTEM_UPDATE_HEADER) return USER_EINVAL;
    if (!vm_copy_from_user(space, scratch, address, size)) return USER_EFAULT;
    /* An eMMC error stops the card for the rest of the boot. */
    const unsigned char *bytes = (const unsigned char *)scratch;
    memcpy(&update.header, bytes, sizeof(update.header));
    for (size_t i = sizeof(update.header); i < size; ++i)
        if (bytes[i]) return failure("Not an SOS2 update", USER_EINVAL);
    if (!header_valid(&update.header))
        return failure("Not an SOS2 update for this device", USER_EINVAL);
    if (update.header.boot_size > system_store_sectors(SYSTEM_BOOT) * 512)
        return failure("Boot image does not fit", USER_EFBIG);
    if (update.header.boot_size > system_store_sectors(SYSTEM_CACHE) * 512)
        return failure("Boot image does not fit in cache", USER_EFBIG);
#ifdef SOS2_BOARD_PC
    /* The staging slot's end holds the boot control block and logs. */
    if (update.header.boot_size > PC_IMAGE_MAX)
        return failure("System image too large", USER_EFBIG);
#endif
    sha256_begin(&update.hash);
    update.total = update.header.total_size;
    update.received = SYSTEM_UPDATE_HEADER;
    update.done = 0;
    update.owner = pid;
    update.state = USER_UPDATE_RECEIVING;
    return 0;
}

/* Accept arbitrary network boundaries, flushing whole eMMC sectors. */
static bool consume(const unsigned char *p, uint32_t n) {
    sha256_add(&update.hash, p, n);
    while (n) {
        uint32_t at = update.received - SYSTEM_UPDATE_HEADER;
        uint32_t in = at % sizeof(cache_piece), take = sizeof(cache_piece) - in;
        if (take > n) take = n;
        memcpy((unsigned char *)cache_piece + in, p, take);
        if ((in + take == sizeof(cache_piece) || at + take == update.header.boot_size) &&
            !system_store_write(SYSTEM_CACHE, (at - in) / 512, cache_piece, (in + take) / 512))
            return false;
        update.received += take;
        p += take;
        n -= take;
    }
    return true;
}

static int32_t receive(uint32_t pid, struct vm_space *space, user_ptr address, uint32_t size) {
    if (update.state != USER_UPDATE_RECEIVING || update.owner != pid || !size ||
        size > USER_UPDATE_WRITE_MAX)
        return USER_EINVAL;
    if (size > update.total - update.received)
        return failure("Download longer than announced", USER_EIO);
    for (uint32_t done = 0; done < size;) {
        uint32_t n = size - done < sizeof(scratch) ? size - done : sizeof(scratch);
        if (!vm_copy_from_user(space, scratch, address + done, n))
            return failure("Update passed a bad buffer", USER_EFAULT);
        if (!consume((const unsigned char *)scratch, n)) return failure(storage_failed, USER_EIO);
        done += n;
        work();
    }
    return 0;
}

#if defined(SOS2_BOARD_PC) || defined(SOS2_BOARD_GTA7LITE)
/* Header fields and ELF program headers can cross sector boundaries. */
static bool image_read(uint32_t offset, void *out, size_t size) {
    if (offset > update.header.boot_size || size > update.header.boot_size - offset) return false;
    unsigned char *to = out;
    while (size) {
        unsigned skip = offset % 512, n = sizeof(cache_piece) - skip;
        if (n > size) n = size;
        const unsigned char *part = image_piece(offset - skip, (skip + n + 511) / 512);
        if (!part) return false;
        memcpy(to, part + skip, n);
        to += n;
        offset += n;
        size -= n;
    }
    return true;
}
#endif

#ifdef SOS2_BOARD_PC
static bool read_pc_elf(const void *source, uint64_t offset, void *out, size_t bytes) {
    const struct pc_image_header *image = source;
    return image_read((uint32_t)(image->kernel_offset + offset), out, bytes);
}

static bool pc_part_valid(uint32_t offset, uint32_t size, uint32_t expected) {
    uint32_t crc = 0;
    while (size) {
        uint32_t n = size < sizeof(scratch) ? size : sizeof(scratch);
        if (!image_read(offset, scratch, n)) return false;
        crc = crc32_ieee_update(crc, scratch, n);
        offset += n;
        size -= n;
        work();
    }
    return crc == expected;
}

/* tools/package_pc.py's system image (include/boot/pc_image.h), as SOS2's
 * UEFI loader starts it (x64's; x86's v86 data disk holds none): its header
 * whole, the kernel's ELF, as this kernel's, and the compressed resources, a
 * SORZ header of their size, in order at 4 KiB boundaries and ending the
 * image, with the installed SATA command line. */
static bool pc_image_valid(void) {
    static struct pc_image_header h;
    static unsigned char header[PC_IMAGE_HEADER];
    if (!image_read(0, header, sizeof(header))) return false;
    memcpy(&h, header, sizeof(h));
    memset(header + offsetof(struct pc_image_header, header_crc), 0, sizeof(h.header_crc));
    uint64_t ramdisk_at = (h.kernel_offset + h.kernel_size + 4095) & ~(uint64_t)4095;
    if (memcmp(h.magic, PC_IMAGE_MAGIC, 8) || h.version != PC_IMAGE_VERSION ||
        h.header_size != PC_IMAGE_HEADER || crc32_ieee(header, sizeof(header)) != h.header_crc ||
        h.kernel_offset != PC_IMAGE_HEADER || h.kernel_size < 64 ||
        h.kernel_size > SYSTEM_BOOT_LIMIT || h.ramdisk_offset != ramdisk_at ||
        h.ramdisk_size <= BOOT_BUNDLE_HEADER || h.ramdisk_size > SYSTEM_BOOT_LIMIT ||
        h.image_size != ((h.ramdisk_offset + h.ramdisk_size + 4095) & ~(uint64_t)4095) ||
        h.image_size != update.header.boot_size)
        return false;
    struct pc_elf_layout layout;
    unsigned char resources[16];
    if (pc_elf_check(&h, h.kernel_size, read_pc_elf, &layout) ||
        !image_read((uint32_t)h.ramdisk_offset, resources, sizeof(resources)) ||
        le32(resources) != BOOT_BUNDLE_MAGIC || le32(resources + 4) != BOOT_BUNDLE_VERSION ||
        le32(resources + 8) != BOOT_BUNDLE_HEADER ||
        le32(resources + 12) != h.ramdisk_size - BOOT_BUNDLE_HEADER)
        return false;
    return !memcmp(h.command_line, PC_INSTALL_COMMAND, sizeof(PC_INSTALL_COMMAND)) &&
           pc_part_valid((uint32_t)h.kernel_offset, (uint32_t)h.kernel_size, h.kernel_crc) &&
           pc_part_valid((uint32_t)h.ramdisk_offset, (uint32_t)h.ramdisk_size, h.ramdisk_crc);
}
#elif !defined(SOS2_BOARD_GTA7LITE)
/* An image the phone's loader (lk2nd on the Redmi 2, the stock bootloader
 * on the Nexus 5) starts as the installed system: the kernel at its address
 * with the DTB after it, the compressed resources as the ramdisk, where the
 * loader puts one, no second stage, and a command
 * line that keeps data on the eMMC, parsed as the next boot will: it fits
 * the 255 bytes of sos2.* arguments the kernel keeps, and nothing else may
 * join it. */
static bool boot_image_valid(void) {
    const unsigned char *image = image_piece(0, 8);
    if (!image) return false;
    uint32_t kernel = le32(image + 8), ramdisk = le32(image + 16);
    uint64_t at =
        ANDROID_PAGE + ((uint64_t)kernel + ANDROID_PAGE - 1) / ANDROID_PAGE * ANDROID_PAGE;
    if (memcmp(image, "ANDROID!", 8) || kernel < 64 || le32(image + 12) != KERNEL_ADDRESS ||
        ramdisk <= BOOT_BUNDLE_HEADER || le32(image + 20) != BOOT_RAMDISK_BASE ||
        le32(image + 24) || le32(image + 32) != TAGS_ADDRESS || le32(image + 36) != ANDROID_PAGE ||
        at + ((uint64_t)ramdisk + ANDROID_PAGE - 1) / ANDROID_PAGE * ANDROID_PAGE !=
            update.header.boot_size ||
        le32(image + ANDROID_PAGE + 0x24) != 0x016f2818)
        return false;
    const char *cmdline = (const char *)image + 64, *end = memchr(cmdline, 0, 512);
    for (unsigned i = 608; i < 608 + 1024; ++i)
        if (image[i]) return false;
    if (!end || (size_t)(end - cmdline) >= sizeof(((struct platform_devices *)0)->bootargs) ||
        !storage_installed(cmdline, 512)) return false;
    const unsigned char *resources = image_piece((uint32_t)at, 1);
    return resources && le32(resources) == BOOT_BUNDLE_MAGIC &&
           le32(resources + 4) == BOOT_BUNDLE_VERSION &&
           le32(resources + 8) == BOOT_BUNDLE_HEADER &&
           le32(resources + 12) == ramdisk - BOOT_BUNDLE_HEADER;
}
#endif

/* A checked boot image: its first sector cleared, so that from now
 * until the last write no release starts, then WRITING. */
static int32_t install_begin(void) {
    restart_due = false;
    update.state = USER_UPDATE_WRITING;
    update.done = 512;
    memset(sector, 0, sizeof(sector));
    if (!system_store_write(SYSTEM_BOOT, 0, sector, 1) || !system_store_sync())
        return failure(boot_failed, USER_EIO);
    return USER_EAGAIN;
}

/* Up to STEP_US of writing, then of reading back, then the first sector:
 * USER_EAGAIN until the image is installed. */
static int32_t install_step(void) {
    const struct system_update_header *h = &update.header;
    uint64_t start = time_us();
    if (update.state == USER_UPDATE_WRITING) {
        while (update.done < h->boot_size) {
            if (time_us() - start >= STEP_US) return USER_EAGAIN;
            unsigned n = image_sectors(update.done);
            const unsigned char *source = image_piece(update.done, n);
            if (!source || !system_store_write(SYSTEM_BOOT, update.done / 512, source, n))
                return failure(boot_failed, USER_EIO);
            update.done += n * 512;
            work();
        }
        if (!system_store_sync()) return failure(boot_failed, USER_EIO);
        update.state = USER_UPDATE_CHECKING;
        update.done = 512;
        return USER_EAGAIN;
    }
    if (update.state == USER_UPDATE_CHECKING) {
        while (update.done < h->boot_size) {
            if (time_us() - start >= STEP_US) return USER_EAGAIN;
            unsigned n = image_sectors(update.done);
            const unsigned char *source = image_piece(update.done, n);
            if (!source || !system_store_read(SYSTEM_BOOT, update.done / 512, scratch, n) ||
                memcmp(scratch, source, n * 512))
                return failure(boot_failed, USER_EIO);
            update.done += n * 512;
            work();
        }
        /* The first sector last: from here the loader starts the new image. */
        const unsigned char *first = image_piece(0, 1);
        if (!first || !system_store_write(SYSTEM_BOOT, 0, first, 1) || !system_store_sync() ||
            !system_store_read(SYSTEM_BOOT, 0, scratch, 1) || memcmp(scratch, first, 512))
            return failure(boot_failed, USER_EIO);
        drop();
        update.state = USER_UPDATE_DONE;
#ifdef PC_TRIALS
        if (trial.keeping) {
            trial.keeping = false;
            trial.deadline = 0;
            pc_log("trial: kept; system %08x is installed", trial.crc);
            say("Kept; this system is installed");
            return 0;
        }
#endif
        restart_due = true;
        say("Installed; restart to use it");
        return 0;
    }
    return USER_EINVAL;
}

#ifdef SOS2_BOARD_GTA7LITE
static bool tablet_update_valid(void);
#endif

/* Verify the staged bytes after flushing and before clearing the boot header. */
static bool cache_valid(const uint8_t expected[32]) {
    struct sha256 hash;
    uint8_t digest[32];
    if (!system_store_sync()) return false;
    sha256_begin(&hash);
    for (uint32_t at = 0; at < update.header.boot_size;) {
        unsigned n = image_sectors(at);
        const unsigned char *part = image_piece(at, n);
        if (!part) return false;
        sha256_add(&hash, part, n * 512);
        at += n * 512;
        work();
    }
    sha256_end(&hash, digest);
    return !memcmp(digest, expected, 32);
}

/* A whole received file, staged and checked: 0, or the failure. */
static int32_t received_valid(void) {
    const struct system_update_header *h = &update.header;
    uint8_t digest[32];
    if (update.received != h->total_size) return failure("The download ended early", USER_EIO);
    sha256_end(&update.hash, digest);
    if (memcmp(digest, h->boot_sha256, 32))
        return failure("Boot image does not match its SHA-256", USER_EIO);
    if (!cache_valid(digest)) return failure("Cache verification failed", USER_EIO);
#ifdef SOS2_BOARD_GTA7LITE
    if (!tablet_update_valid()) return failure("Boot image not for this device", USER_EINVAL);
#elif defined(SOS2_BOARD_PC)
    if (!pc_image_valid()) return failure("System image not for this PC", USER_EINVAL);
#else
    if (!boot_image_valid()) return failure("Boot image not for this device", USER_EINVAL);
#endif
    return 0;
}

static int32_t finish(uint32_t pid) {
    if (update.owner != pid) return USER_EINVAL;
    if (update.state == USER_UPDATE_RECEIVING) {
        int32_t result = received_valid();
        return result ? result : install_begin();
    }
    return install_step();
}

static int32_t restart(void) {
    /* Until the boot image's last write, the boot partition starts nothing. */
    if (boot_open()) return USER_EBUSY;
#ifdef PC_TRIALS
    pc_log("restart asked for");
    if (kernel_io_active()) pc_log_persist();
#endif
    say(machine_restart());
    return USER_EIO;
}

/* Samsung's download mode, which the tablet's LK starts when the reboot
 * reason asks for it; cleared again if the restart does not happen. */
static int32_t restart_download(void) {
    if (!board_drivers.download_mode) return USER_ENODEV;
    if (boot_open()) return USER_EBUSY;
    if (!board_drivers.download_mode(true)) return USER_ENODEV;
    int32_t result = restart();
    (void)board_drivers.download_mode(false);
    return result;
}

bool system_update_busy(void) { return boot_open(); }

#ifdef SOS2_BOARD_GTA7LITE
/* fastboot's downloads (boards/gta7lite/fastboot.c) hold the update in place
 * of a process, which no pid matches. */
enum { FASTBOOT_OWNER = UINT32_MAX, TABLET_KERNEL = 0x40080000, TABLET_HEADER = 1660 };

static uint32_t page_align(uint32_t n) {
    return (n + ANDROID_PAGE - 1) & ~(uint32_t)(ANDROID_PAGE - 1);
}

/* The image's bytes at offset, which may cross from one piece to the next. */
static bool image_is(uint32_t offset, const void *bytes, uint32_t n) {
    return n <= sizeof(scratch) && image_read(offset, scratch, n) && !memcmp(scratch, bytes, n);
}

/* tools/package_gta7lite.py's installed image: an Android boot image header
 * v2 with 2 KiB pages; a gzip kernel at LK's address; the compressed
 * resources as the ramdisk, a SORZ header of its size; no second stage or
 * recovery DTBO; a device tree or DT table; Samsung's trailer ending the
 * image. Its command line keeps LK's 64-bit switch and the installed
 * system's storage. */
static bool tablet_image_valid(uint32_t size) {
    static const unsigned char gzip[2] = {0x1f, 0x8b}, fdt[4] = {0xd0, 0x0d, 0xfe, 0xed},
                               dt_table[4] = {0xd7, 0xb7, 0xab, 0x1e};
    const unsigned char *h = image_piece(0, 4);
    if (!h) return false;
    uint32_t kernel = le32(h + 8), ramdisk = le32(h + 16);
    uint32_t dtb = le32(h + 1648);
    if (memcmp(h, "ANDROID!", 8) || kernel < 64 || kernel > SYSTEM_BOOT_LIMIT ||
        le32(h + 12) != TABLET_KERNEL || ramdisk <= BOOT_BUNDLE_HEADER ||
        ramdisk > SYSTEM_BOOT_LIMIT || le32(h + 24) || le32(h + 36) != ANDROID_PAGE ||
        le32(h + 40) != 2 || le32(h + 1632) || le32(h + 1644) != TABLET_HEADER || !dtb ||
        dtb > SYSTEM_BOOT_LIMIT)
        return false;
    uint64_t ramdisk_at = ANDROID_PAGE + (uint64_t)page_align(kernel);
    uint64_t dtb_at = ramdisk_at + page_align(ramdisk);
    const char *cmdline = (const char *)h + 64;
    for (unsigned i = 608; i < 608 + 1024; ++i)
        if (h[i]) return false;
    if (!memchr(cmdline, 0, 512) || !storage_installed(cmdline, 512)) return false;
    static const char bootopt[] = "bootopt=64S3,32N2,64N2";
    size_t at = 0, n, own = 0;
    bool option = false;
    for (const char *t; (t = token(cmdline, 512, &at, &n));) {
        if (n == sizeof(bootopt) - 1 && !memcmp(t, bootopt, n)) option = true;
        if (n >= 5 && !memcmp(t, "sos2.", 5)) {
            if (own) ++own;
            own += n;
            if (own >= sizeof(((struct platform_devices *)0)->bootargs)) return false;
        }
    }
    if (!option || dtb_at + page_align(dtb) + 16 != size || !image_is(ANDROID_PAGE, gzip, 2) ||
        !image_is(size - 16, "SEANDROIDENFORCE", 16) ||
        !(image_is((uint32_t)dtb_at, fdt, 4) || image_is((uint32_t)dtb_at, dt_table, 4)))
        return false;
    const unsigned char *resources = image_piece((uint32_t)ramdisk_at, 1);
    return resources && le32(resources) == BOOT_BUNDLE_MAGIC &&
           le32(resources + 4) == BOOT_BUNDLE_VERSION && le32(resources + 8) == BOOT_BUNDLE_HEADER &&
           le32(resources + 12) == ramdisk - BOOT_BUNDLE_HEADER;
}

/* A downloaded update's image (sos2-gta7lite.update): header_valid wants
 * whole 2 KiB pages, so the image, which Samsung's trailer ends 16 bytes
 * into a page, comes padded with zeros to the next page; its own header
 * gives its end. */
static bool tablet_update_valid(void) {
    const unsigned char *h = image_piece(0, 4);
    if (!h) return false;
    uint32_t kernel = le32(h + 8), ramdisk = le32(h + 16), dtb = le32(h + 1648);
    if (kernel > SYSTEM_BOOT_LIMIT || ramdisk > SYSTEM_BOOT_LIMIT || dtb > SYSTEM_BOOT_LIMIT)
        return false;
    uint64_t size =
        ANDROID_PAGE + (uint64_t)page_align(kernel) + page_align(ramdisk) + page_align(dtb) + 16;
    if (size > update.header.boot_size || page_align((uint32_t)size) != update.header.boot_size)
        return false;
    unsigned padding = update.header.boot_size - (uint32_t)size;
    if (!image_read((uint32_t)size, scratch, padding)) return false;
    for (unsigned i = 0; i < padding; ++i)
        if (((unsigned char *)scratch)[i]) return false;
    return tablet_image_valid((uint32_t)size);
}

uint32_t system_update_boot_capacity(void) {
    uint64_t bytes = system_store_sectors(SYSTEM_BOOT) * 512;
    return bytes < SYSTEM_BOOT_LIMIT ? (uint32_t)bytes : SYSTEM_BOOT_LIMIT;
}

uint32_t system_update_boot_partition(void) {
    uint64_t bytes = system_store_sectors(SYSTEM_BOOT) * 512;
    return bytes < UINT32_MAX ? (uint32_t)bytes : 0;
}

const char *system_update_boot_begin(uint32_t size) {
    if (!system_store_sectors(SYSTEM_BOOT) || !system_store_sectors(SYSTEM_CACHE))
        return "not the installed system";
    /* An earlier download that no flash wrote is dropped for this one. */
    if (boot_open() || (update.state == USER_UPDATE_RECEIVING && update.owner != FASTBOOT_OWNER))
        return "an update is in progress";
    if (size <= ANDROID_PAGE || size > SYSTEM_BOOT_LIMIT) return "not a boot image's size";
    /* Samsung's trailer ends the image 16 bytes into a sector: it is written
     * padded with zeros to whole sectors, boot_size, while total is its size. */
    uint32_t padded = (size + 511) & ~511u;
    if (padded > system_store_sectors(SYSTEM_BOOT) * 512) return "too large for the boot partition";
    if (padded > system_store_sectors(SYSTEM_CACHE) * 512)
        return "too large for the cache partition";
    drop();
    update.state = USER_UPDATE_IDLE;
    update.message[0] = 0;
    update.header = (struct system_update_header){.boot_size = padded};
    update.total = size;
    update.received = update.done = 0;
    update.owner = FASTBOOT_OWNER;
    update.state = USER_UPDATE_RECEIVING;
    return 0;
}

const char *system_update_boot_receive(bool (*read)(void *data, uint32_t size)) {
    if (update.owner != FASTBOOT_OWNER || update.state != USER_UPDATE_RECEIVING)
        return "no download begun";
    sha256_begin(&update.hash);
    while (update.received < update.total) {
        uint32_t n = update.total - update.received;
        if (n > sizeof(scratch)) n = sizeof(scratch);
        bool received = read(scratch, n);
        uint32_t padded = (n + 511) & ~511u;
        memset((unsigned char *)scratch + n, 0, padded - n);
        if (!received || !system_store_write(SYSTEM_CACHE, update.received / 512, scratch, padded / 512)) {
            system_update_boot_abandon();
            return received ? storage_failed : "the download stopped";
        }
        sha256_add(&update.hash, scratch, padded);
        update.received += n;
    }
    sha256_end(&update.hash, update.header.boot_sha256);
    return 0;
}

const char *system_update_boot_install(void (*progress)(uint32_t done, uint32_t total,
                                                        bool checking)) {
    if (update.owner != FASTBOOT_OWNER || update.state != USER_UPDATE_RECEIVING ||
        update.received != update.total)
        return "nothing downloaded";
    if (!cache_valid(update.header.boot_sha256) || !tablet_image_valid(update.total)) {
        (void)failure("Not an installed SOS2 image for this tablet", USER_EINVAL);
        return update.message;
    }
    int32_t result = install_begin();
    while (result == USER_EAGAIN) {
        progress(update.done, update.header.boot_size, update.state == USER_UPDATE_CHECKING);
        result = install_step();
    }
    return result ? update.message : 0;
}

void system_update_boot_abandon(void) {
    if (update.owner != FASTBOOT_OWNER || boot_open()) return;
    drop();
    update.state = USER_UPDATE_IDLE;
    update.message[0] = 0;
}
#endif

int32_t system_update_restart(bool download_mode) {
    return download_mode ? restart_download() : restart();
}

const char *system_update_running_release(void) { return release; }

static int32_t cancel(uint32_t pid) {
    if (!pid || update.owner != pid) return USER_EINVAL;
    if (boot_open()) return USER_EBUSY;
    drop();
    update.state = USER_UPDATE_IDLE;
    update.message[0] = 0;
    return 0;
}

#ifdef PC_TRIALS
/* The next start runs the received system from the staging slot, once. */
static int32_t try_system(uint32_t pid, uint32_t minutes) {
    if (update.owner != pid || update.state != USER_UPDATE_RECEIVING) return USER_EINVAL;
    if (!minutes || minutes > PC_TRIAL_MINUTES_MAX) return USER_EINVAL;
    int32_t result = received_valid();
    if (result) return result;
    static struct pc_image_header h;
    struct pc_boot_control control;
    if (!image_read(0, &h, sizeof(h))) return failure(storage_failed, USER_EIO);
    pc_control_read(&control);
    control.trial = 1;
    control.trial_header_crc = h.header_crc;
    control.trial_minutes = minutes;
    if (!pc_control_write(&control)) return failure(storage_failed, USER_EIO);
    drop();
    update.state = USER_UPDATE_DONE;
    pc_log("trial: system %08x for %u minutes at the next start", h.header_crc, minutes);
    say("Restart to try it");
    return 0;
}

/* The system on trial, installed as a system update is: USER_EAGAIN
 * until it is. */
static int32_t keep(uint32_t pid) {
    if (boot_open()) return trial.keeping && update.owner == pid ? install_step() : USER_EBUSY;
    if (!trial.deadline) return USER_EINVAL;
    if (!can_install()) return USER_ENODEV;
    if (update.state == USER_UPDATE_RECEIVING && update.owner != pid) return USER_EBUSY;
    drop();
    update.state = USER_UPDATE_IDLE;
    update.message[0] = 0;
    static struct pc_image_header h;
    update.header = (struct system_update_header){.boot_size = PC_IMAGE_MAX};
    if (!image_read(0, &h, sizeof(h))) return failure(storage_failed, USER_EIO);
    update.header.boot_size = h.image_size <= PC_IMAGE_MAX ? (uint32_t)h.image_size : 0;
    if (h.header_crc != trial.crc || !pc_image_valid())
        return failure("The staged system is not the one on trial", USER_EINVAL);
    update.owner = pid;
    trial.keeping = true;
    int32_t result = install_begin();
    if (result != USER_EAGAIN) trial.keeping = false;
    return result;
}

static int32_t read_log(struct vm_space *space, user_ptr address, uint32_t size, bool previous) {
    uint32_t done = 0;
    while (done < size) {
        uint32_t n = size - done < sizeof(scratch) ? size - done : sizeof(scratch);
        int32_t got = pc_log_read(previous, done, scratch, n);
        if (got < 0) return USER_ENOENT;
        if (!got) break;
        if (!vm_copy_to_user(space, address + done, scratch, (size_t)got)) return USER_EFAULT;
        done += (uint32_t)got;
        work();
    }
    return (int32_t)done;
}

static int32_t install_loader(struct vm_space *space, user_ptr address, uint32_t size) {
    if (!size || size > USER_UPDATE_LOADER_MAX) return USER_EINVAL;
    if (!can_install()) return USER_ENODEV;
    unsigned pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    void *file = vm_cpu_alloc(pages);
    if (!file) return USER_ENOMEM;
    bool copied = vm_copy_from_user(space, file, address, size);
    const char *problem = copied ? pc_loader_install(file, size) : 0;
    vm_cpu_free(file, pages);
    if (!copied) return USER_EFAULT;
    pc_log("loader: %u bytes: %s", size, problem ? problem : "installed");
    say(problem ? problem : "Loader installed");
    return problem ? USER_EIO : 0;
}

/* A trial's deadline, once no write to the boot slot is under way. */
static bool trial_due(void) {
    return trial.deadline && time_us() >= trial.deadline && !boot_open();
}

bool system_update_pending(void) { return trial_due() || pc_log_persist_pending(); }

void system_update_service(void) {
    if (trial_due()) {
        pc_log("trial: %u minutes are up; restarting into the installed system", trial.minutes);
        pc_log_persist();
        const char *problem = machine_restart();
        pc_log("trial: restart failed: %s", problem);
        trial.deadline = 0;
    }
    if (pc_log_persist_pending()) pc_log_persist();
}
#else
bool system_update_pending(void) { return false; }

void system_update_service(void) { }
#endif

int32_t system_update_call(uint32_t pid, struct vm_space *space, uint32_t op, user_ptr address,
                           uint32_t size) {
    worked_at = time_us();
    switch (op) {
#ifdef PC_TRIALS
        case USER_UPDATE_TRY: return address ? USER_EINVAL : try_system(pid, size);
        case USER_UPDATE_KEEP: return address || size ? USER_EINVAL : keep(pid);
        case USER_UPDATE_LOG:
        case USER_UPDATE_LOG_PREVIOUS:
            return read_log(space, address, size, op == USER_UPDATE_LOG_PREVIOUS);
        case USER_UPDATE_LOADER: return install_loader(space, address, size);
#else
        case USER_UPDATE_TRY:
        case USER_UPDATE_KEEP:
        case USER_UPDATE_LOG:
        case USER_UPDATE_LOG_PREVIOUS:
        case USER_UPDATE_LOADER: return USER_ENODEV;
#endif
        case USER_UPDATE_BEGIN: return begin(pid, space, address, size);
        case USER_UPDATE_WRITE: return receive(pid, space, address, size);
        case USER_UPDATE_FINISH: return address || size ? USER_EINVAL : finish(pid);
        case USER_UPDATE_RESTART: return address || size ? USER_EINVAL : restart();
        case USER_UPDATE_CANCEL: return address || size ? USER_EINVAL : cancel(pid);
        case USER_UPDATE_DOWNLOAD: return address || size ? USER_EINVAL : restart_download();
        default: return USER_EINVAL;
    }
}

void system_update_release(uint32_t pid) {
    if (!pid || update.owner != pid) return;
    /* Past the first sector, only the whole write leaves a phone that starts:
     * the service worker completes it even after Update closes. */
    if (boot_open()) {
        while (finish(pid) == USER_EAGAIN) continue;
        return;
    }
    (void)failure("Update closed before completion", 0);
}
