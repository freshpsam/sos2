#include "update.h"
#include "boot/arguments.h"
#include "boot/arm_trial.h"
#include "storage/storage.h"
#include "board.h"
#include "storage/fs.h"
#include "boot/runtime_files.h"
#include "process/kernel_io.h"
#include "sha256.h"
#include "platform.h"
#include "wire.h"
#include "machine.h"
#include <stddef.h>
#if defined(SOS2_BOARD_PC) && defined(__x86_64__)
/* An installed x64 PC tries systems from its staging slot, and logs. */
#define PC_TRIALS 1
#define TRIAL_MINUTES_MAX PC_TRIAL_MINUTES_MAX
#include "pc/pc.h"
#include "pc/image.h"
static const char boot_failed[] =
    "System write failed. Keep the SOS2 partition intact and boot Linux.";
#else
static const char boot_failed[] = "Boot image write failed; flash flash-boot.img";
#define pc_log(...) ((void)0)
static bool pc_log_persist_pending(void) { return false; }
static void pc_log_persist(void) { }
#endif

/* The formats are in sdk/include/user_abi.h, written by
 * tools/package/redmi2.py, tools/package/gta7lite.py and
 * tools/package/nexus5.py. A system update is a whole boot image: kernel,
 * device tree and compressed resources. It is staged in the cache partition
 * and checked against its SHA-256 and the shape the device's loader starts
 * (lk2nd on the phone, Samsung's LK on the tablet, the stock bootloader on
 * the Nexus 5); then the boot partition's first sector, which the loader
 * needs to start an image, is cleared, the rest is written and read back, and
 * the first sector is written last. Until it is cleared the old image is
 * untouched; from then until the last write, which continues even if Update
 * closes, an interruption leaves no image to start: the phone falls back to
 * lk2nd's fastboot, the tablet to download mode, the Nexus 5 to its
 * bootloader's fastboot. The SHA-256s guard against damage, not against
 * whoever publishes the files. */
enum {
    WORK_US = 2000,  /* of eMMC or hashing work before the desktop runs */
    STEP_US = 250000 /* of writing or reading back per FINISH, between progress reports */
};

#ifndef SOS2_DEVICE
#define SOS2_UPDATE_BOARD_ID "qemu"
#endif
static const char board[16] = SOS2_UPDATE_BOARD_ID;
_Static_assert(sizeof(board) == sizeof(((struct user_update_info *)0)->board), "INFO's board");
_Static_assert(sizeof(struct user_update_header) == 128, "update header layout");

static struct {
    uint32_t state, owner; /* owner: the receiving process */
    struct user_update_header header;
    struct sha256 hash;
    uint32_t received, total, done;     /* bytes of the file; of the image written or read back */
    char message[64];
} update;

static char release[sizeof(((struct user_update_info *)0)->release)];
static bool restart_due; /* an installed system update waits for a restart */
/* The system on trial, which runs until the deadline: on ARM the installed
 * kernel passed the whole verified update header to it, on a PC the loader
 * its image header's CRC. */
static struct {
    uint32_t minutes, crc;
    uint64_t deadline, retry_at; /* deadline: 0 without one */
    bool queued, keeping;        /* one waits for the next start; it is being installed */
} trial;

static bool staging_reserved(void) { return trial.queued || trial.deadline; }

bool system_update_on_trial(void) { return trial.deadline != 0; }

static uint64_t worked_at;
/* The service worker is serialized, so one buffer serves every request. */
static uint32_t scratch[1024], sector[128];
/* The boot image starts at sector zero of the disposable cache partition. */
static uint32_t cache_piece[1024];

static bool can_install(void) {
    return fs_persistent_ready() && storage_sectors(SYSTEM_BOOT) && storage_sectors(SYSTEM_CACHE);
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
    watchdog_feed();
    kernel_io_wait();
    worked_at = time_us();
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
    if (boot_storage_installed(d->bootargs)) (void)storage_init(d, true);
    const struct runtime_file *f = runtime_file_find("/system/release");
    if (f && f->size && f->size < sizeof(release) && printable(runtime_file_data(f), f->size))
        memcpy(release, runtime_file_data(f), f->size);
#ifdef PC_TRIALS
    pc_log("release: %s", release[0] ? release : "(none)");
    /* Even if the disk does not work: the deadline ends such a trial. */
    trial_init(d->bootargs);
#elif defined(ARM_TRIALS)
    /* Keep the deadline even if adopting storage failed in the new kernel. */
    const struct arm_trial *running = arm_trial_current();
    if (running) {
        trial.minutes = running->minutes;
        trial.deadline = time_us() + (uint64_t)trial.minutes * 60000000;
    }
#endif
}

static void say(const char *text) {
    size_t n = strlen(text);
    if (n >= sizeof(update.message)) n = sizeof(update.message) - 1;
    memcpy(update.message, text, n);
    update.message[n] = 0;
}

/* What was received is dropped. */
static void reset(void) {
    update.owner = 0;
    update.state = USER_UPDATE_IDLE;
    update.message[0] = 0;
}

/* The region whose image is read: the staged one, or on a PC, while
 * save_staged looks at it, the installed one. */
static enum system_region image_region = SYSTEM_CACHE;

/* Read whole sectors of the image into the shared cache buffer, once the
 * desktop has had its turn. */
const unsigned char *update_image_piece(uint32_t offset, unsigned sectors) {
    work();
    if (!storage_read(image_region, offset / 512, cache_piece, sectors)) return 0;
    return (const unsigned char *)cache_piece;
}

/* The next run of whole sectors to write or read back. */
static unsigned image_sectors(uint32_t offset) {
    uint32_t n = (update.header.boot_size - offset) / 512;
    return n < 8 ? n : 8;
}

/* From the first sector's clearing until the install's end, the boot
 * partition starts nothing. */
bool system_update_busy(void) {
    return update.state == USER_UPDATE_WRITING || update.state == USER_UPDATE_CHECKING;
}

static int32_t failure(const char *text, int32_t error) {
    /* An interrupted commit may already have cleared the boot header.
     * Leave recovery available instead of rebooting on a timer. */
    if (system_update_busy() && trial.keeping) {
        trial.deadline = 0;
        trial.keeping = false;
    }
    update.owner = 0;
    update.state = USER_UPDATE_FAILED;
    say(text);
    return error;
}

static const char storage_failed[] = "Storage failed. Reboot to try again.";

int32_t system_update_info(struct vm_space *space, user_ptr address) {
    struct user_update_info info = {.state = update.state,
                                    .flags = (can_install() ? USER_UPDATE_INSTALLS : 0) |
                                             (restart_due ? USER_UPDATE_RESTART_DUE : 0)};
    if (system_update_on_trial()) info.flags |= USER_UPDATE_TRIAL;
    if (board_drivers.download_available && board_drivers.download_available())
        info.flags |= USER_UPDATE_DOWNLOAD_MODE;
    if (update.state == USER_UPDATE_RECEIVING) {
        info.done = update.received;
        info.total = update.total;
    } else if (system_update_busy()) {
        info.done = update.done;
        info.total = update.header.boot_size;
    }
    memcpy(info.release, release, sizeof(release));
    memcpy(info.message, update.message, sizeof(update.message));
    memcpy(info.board, board, sizeof(board));
    return vm_copy_to_user(space, address, &info, sizeof(info)) ? 0 : USER_EFAULT;
}

/* The image then fits either region of the installed system (storage_init). */
static bool header_valid(const struct user_update_header *h) {
    return user_update_valid(h) && !memcmp(h->board, board, sizeof(board)) &&
           h->boot_size <= SYSTEM_BOOT_LIMIT;
}

#ifdef PC_TRIALS
/* The header of an image no update header describes, whose size it gives. */
static bool pc_image_header(struct pc_image_header *h) {
    const unsigned char *piece = update_image_piece(0, 1);
    if (!piece) return false;
    memcpy(h, piece, sizeof(*h));
    update.header = (struct user_update_header){
        .boot_size = h->image_size <= PC_IMAGE_MAX ? (uint32_t)h->image_size : 0};
    return true;
}
#endif

static bool staged_image_valid(void) {
#ifdef TRIAL_MINUTES_MAX
    return update_image_valid(update.header.boot_size);
#else
    return false; /* Nothing installs here. */
#endif
}

/* A checked boot image: its first sector cleared, so that from now
 * until the last write no release starts, then WRITING. */
static int32_t install_begin(void) {
    restart_due = false;
    update.state = USER_UPDATE_WRITING;
    update.done = 512;
    memset(sector, 0, sizeof(sector));
    if (!storage_write(SYSTEM_BOOT, 0, sector, 1) || !storage_sync())
        return failure(boot_failed, USER_EIO);
    return USER_EAGAIN;
}

/* Up to STEP_US of writing, then of reading back, then the first sector:
 * USER_EAGAIN until the image is installed. */
static int32_t install_step(void) {
    if (!system_update_busy()) return USER_EINVAL;
    bool writing = update.state == USER_UPDATE_WRITING;
    for (uint64_t start = time_us(); update.done < update.header.boot_size;) {
        if (time_us() - start >= STEP_US) return USER_EAGAIN;
        unsigned n = image_sectors(update.done);
        const unsigned char *source = update_image_piece(update.done, n);
        if (!source ||
            !(writing ? storage_write(SYSTEM_BOOT, update.done / 512, source, n)
                      : storage_read(SYSTEM_BOOT, update.done / 512, scratch, n) &&
                            !memcmp(scratch, source, n * 512)))
            return failure(boot_failed, USER_EIO);
        update.done += n * 512;
    }
    if (writing) {
        if (!storage_sync()) return failure(boot_failed, USER_EIO);
        update.state = USER_UPDATE_CHECKING;
        update.done = 512;
        return USER_EAGAIN;
    }
    /* The first sector last: from here the loader starts the new image. */
    const unsigned char *first = update_image_piece(0, 1);
    if (!first || !storage_write(SYSTEM_BOOT, 0, first, 1) || !storage_sync() ||
        !storage_read(SYSTEM_BOOT, 0, scratch, 1) || memcmp(scratch, first, 512))
        return failure(boot_failed, USER_EIO);
    update.owner = 0;
    update.state = USER_UPDATE_DONE;
    if (trial.keeping) {
        trial.keeping = false;
        trial.deadline = 0;
        pc_log("trial: kept; system %08x is installed", trial.crc);
        say("Kept; this system is installed");
        return 0;
    }
    restart_due = true;
    say("Installed; restart to use it");
    return 0;
}

#ifdef PC_TRIALS
/* After an interrupted install the loader starts the staged image, which
 * the next download would overwrite: it goes to the system slot first, so
 * that one of the two always starts. */
static int32_t save_staged(void) {
    static struct pc_image_header h;
    image_region = SYSTEM_BOOT;
    bool starts = pc_image_header(&h) && staged_image_valid();
    image_region = SYSTEM_CACHE;
    if (starts || !pc_image_header(&h) || !staged_image_valid()) return 0;
    pc_log("update: system slot does not start; installing the staged system %08x", h.header_crc);
    int32_t result = install_begin();
    while (result == USER_EAGAIN) result = install_step();
    if (result) return result;
    restart_due = false; /* It is the running one. */
    update.message[0] = 0;
    return 0;
}
#endif

static int32_t begin(uint32_t pid, struct vm_space *space, user_ptr address, uint32_t size) {
    if (!can_install()) return USER_ENODEV;
    if (staging_reserved()) {
        say("Keep the trial or reboot before staging another update");
        return USER_EBUSY;
    }
    if (system_update_busy() || (update.state == USER_UPDATE_RECEIVING && update.owner != pid))
        return USER_EBUSY;
    reset();
    _Static_assert(sizeof(scratch) == USER_UPDATE_HEADER, "the header is read whole");
    if (size != sizeof(scratch)) return USER_EINVAL;
    if (!vm_copy_from_user(space, scratch, address, size)) return USER_EFAULT;
    memcpy(&update.header, scratch, sizeof(update.header));
    if (!all_zero((const char *)scratch + sizeof(update.header), size - sizeof(update.header)))
        return failure("Not an SOS2 update", USER_EINVAL);
    if (!header_valid(&update.header))
        return failure("Not an SOS2 update for this device", USER_EINVAL);
#ifdef PC_TRIALS
    /* The staging slot's end holds the boot control block and logs. */
    if (update.header.boot_size > PC_IMAGE_MAX)
        return failure("System image too large", USER_EFBIG);
    const struct user_update_header next = update.header;
    int32_t saved = save_staged();
    if (saved) return saved;
    update.header = next;
#endif
    sha256_begin(&update.hash);
    update.total = update.header.total_size;
    update.received = USER_UPDATE_HEADER;
    update.done = 0;
    update.owner = pid;
    update.state = USER_UPDATE_RECEIVING;
    return 0;
}

/* Accept arbitrary network boundaries, flushing whole eMMC sectors. */
static bool consume(const unsigned char *p, uint32_t n) {
    sha256_add(&update.hash, p, n);
    while (n) {
        uint32_t at = update.received - USER_UPDATE_HEADER;
        uint32_t in = at % sizeof(cache_piece), take = sizeof(cache_piece) - in;
        if (take > n) take = n;
        memcpy((unsigned char *)cache_piece + in, p, take);
        if ((in + take == sizeof(cache_piece) || at + take == update.header.boot_size) &&
            !storage_write(SYSTEM_CACHE, (at - in) / 512, cache_piece, (in + take) / 512))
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

/* Hash the staged bytes after flushing. */
static bool cache_hash(uint8_t digest[32]) {
    struct sha256 hash;
    if (!storage_sync()) return false;
    sha256_begin(&hash);
    for (uint32_t at = 0; at < update.header.boot_size;) {
        unsigned n = image_sectors(at);
        const unsigned char *part = update_image_piece(at, n);
        if (!part) return false;
        sha256_add(&hash, part, n * 512);
        at += n * 512;
    }
    sha256_end(&hash, digest);
    return true;
}

/* Verify the staged bytes after flushing and before clearing the boot header. */
static bool cache_valid(const uint8_t expected[32]) {
    uint8_t digest[32];
    return cache_hash(digest) && !memcmp(digest, expected, 32);
}

/* A whole received file, staged and checked: 0, or the failure. */
static int32_t received_valid(void) {
    const struct user_update_header *h = &update.header;
    uint8_t digest[32];
    if (update.received != h->total_size) return failure("The download ended early", USER_EIO);
    sha256_end(&update.hash, digest);
    if (memcmp(digest, h->boot_sha256, 32))
        return failure("Boot image does not match its SHA-256", USER_EIO);
    if (!cache_valid(digest)) return failure("Cache verification failed", USER_EIO);
    if (!staged_image_valid()) return failure("Boot image not for this device", USER_EINVAL);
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
    if (system_update_busy()) return USER_EBUSY;
    pc_log("reboot requested");
    pc_log_persist();
    say(machine_restart());
    return USER_EIO;
}

/* Samsung's download mode, which the tablet's LK starts when the reboot
 * reason asks for it; cleared again if the restart does not happen. */
static int32_t restart_download(void) {
    if (!board_drivers.download_mode) return USER_ENODEV;
    if (system_update_busy()) return USER_EBUSY;
    if (!board_drivers.download_mode(true)) return USER_ENODEV;
    int32_t result = restart();
    (void)board_drivers.download_mode(false);
    return result;
}

#ifdef SOS2_BOARD_GTA7LITE
/* fastboot's downloads (boards/gta7lite/fastboot.c) hold the update in place
 * of a process, which no pid matches. */
enum { FASTBOOT_OWNER = UINT32_MAX };

const char *system_update_boot_begin(uint32_t size) {
    if (!storage_sectors(SYSTEM_BOOT) || !storage_sectors(SYSTEM_CACHE))
        return "not the installed system";
    /* An earlier download that no flash wrote is dropped for this one. */
    if (staging_reserved() || system_update_busy() ||
        (update.state == USER_UPDATE_RECEIVING && update.owner != FASTBOOT_OWNER))
        return "an update is in progress";
    if (size <= ANDROID_PAGE || size > SYSTEM_BOOT_LIMIT) return "not a boot image's size";
    /* Samsung's trailer ends the image 16 bytes into a sector: it is written
     * padded with zeros to whole sectors, boot_size, while total is its size. */
    reset();
    update.header = (struct user_update_header){.boot_size = (size + 511) & ~511u};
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
        if (!received ||
            !storage_write(SYSTEM_CACHE, update.received / 512, scratch, padded / 512)) {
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
    if (!cache_valid(update.header.boot_sha256) || !staged_image_valid()) {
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
    if (update.owner != FASTBOOT_OWNER || system_update_busy()) return;
    reset();
}
#endif

int32_t system_update_restart(bool download_mode) {
    return download_mode ? restart_download() : restart();
}

const char *system_update_running_release(void) { return release; }

static int32_t cancel(uint32_t pid) {
    if (!pid || update.owner != pid) return USER_EINVAL;
    if (system_update_busy()) return USER_EBUSY;
    reset();
    return 0;
}

#ifdef ARM_TRIALS
/* The last sector of Android's disposable cache partition. No boot or
 * userdata sector changes until KEEP. A torn record cannot select a boot. */
struct trial_record {
    char magic[8];
    struct user_update_header header;
    uint32_t minutes, crc;
    uint8_t zero[368];
};
_Static_assert(sizeof(struct trial_record) == 512, "one trial control sector");

static bool record_write(uint64_t at, const struct trial_record *record) {
    return storage_write(SYSTEM_CACHE, at, record, 1) && storage_sync() &&
           storage_read(SYSTEM_CACHE, at, sector, 1) && !memcmp(sector, record, 512);
}

static int32_t arm_queue(uint32_t minutes) {
    uint64_t count = storage_sectors(SYSTEM_CACHE);
    if (count <= update.header.boot_size / 512)
        return failure("No room for a trial record", USER_EFBIG);
    if (!arm_trial_compatible(update.header.boot_size))
        return failure("Trial needs a compatible kernel and device tree", USER_EINVAL);
    struct trial_record record = {.header = update.header, .minutes = minutes};
    memcpy(record.magic, "SOS2TRY1", 8);
    record.crc = crc32_ieee(&record, offsetof(struct trial_record, crc));
    if (record_write(count - 1, &record)) return 0;
    (void)record_write(count - 1, &(struct trial_record){0});
    return failure(storage_failed, USER_EIO);
}

/* The firmware always starts the installed kernel. Consume and flush the
 * request before loading anything from it. A reset at any later point,
 * even in the new kernel's entry code, starts the installed system. */
void system_update_trial_boot(struct platform_devices *d) {
    const struct arm_trial *running = arm_trial_current();
    if (running) {
        memcpy(d->bootargs, running->bootargs, sizeof(d->bootargs));
        d->initrd.size = running->ramdisk_size;
        return;
    }
    if (!boot_storage_installed(d->bootargs) || !storage_init(d, true)) return;
    uint64_t count = storage_sectors(SYSTEM_CACHE);
    struct trial_record record;
    if (!count || !storage_read(SYSTEM_CACHE, count - 1, &record, 1) ||
        memcmp(record.magic, "SOS2TRY1", 8) ||
        crc32_ieee(&record, offsetof(struct trial_record, crc)) != record.crc ||
        !record_write(count - 1, &(struct trial_record){0}))
        return;
    if (!record.minutes || record.minutes > TRIAL_MINUTES_MAX || !header_valid(&record.header) ||
        count <= record.header.boot_size / 512)
        return;
    update.header = record.header;
    if (!staged_image_valid() || !arm_trial_compatible(record.header.boot_size)) return;
    struct arm_trial next = {.header = record.header, .minutes = record.minutes};
    const unsigned char *h = update_image_piece(0, 4);
    if (!h) return;
    next.ramdisk_size = le32(h + 16);
    /* Keep firmware's patched DTB but use the new image's sos2.* options. */
    if (boot_arguments_own(next.bootargs, sizeof(next.bootargs), (const char *)h + 64))
        arm_trial_load(d, &next);
}

/* CPU 0's panic path. Include failures during resource expansion, before
 * system_update_init has started the clock. A commit needs recovery if it
 * fails partway through, so never force a restart during or after one. */
void system_update_trial_panic(void) {
    if (!arm_trial_current() || trial.keeping || (trial.minutes && !trial.deadline)) return;
    for (uint64_t start = time_us(); time_us() - start < 10000000;) watchdog_feed();
    (void)machine_restart();
}
#endif

#ifdef TRIAL_MINUTES_MAX
/* The next start runs the received system from the staging slot, once. */
static int32_t try_system(uint32_t pid, uint32_t minutes) {
    if (update.owner != pid || update.state != USER_UPDATE_RECEIVING) return USER_EINVAL;
    if (!minutes || minutes > TRIAL_MINUTES_MAX) return USER_EINVAL;
    if (restart_due) return failure("Restart the installed update first", USER_EBUSY);
    int32_t result = received_valid();
    if (result) return result;
#ifdef PC_TRIALS
    static struct pc_image_header h;
    struct pc_boot_control control;
    if (!pc_image_header(&h)) return failure(storage_failed, USER_EIO);
    pc_control_read(&control);
    control.trial = 1;
    control.trial_header_crc = h.header_crc;
    control.trial_minutes = minutes;
    if (!pc_control_write(&control)) return failure(storage_failed, USER_EIO);
    pc_log("trial: system %08x for %u minutes at the next start", h.header_crc, minutes);
#else
    result = arm_queue(minutes);
    if (result) return result;
#endif
    trial.queued = true;
    update.owner = 0;
    update.state = USER_UPDATE_DONE;
    say("Reboot to try it");
    return 0;
}

/* The system on trial, installed as a system update is: USER_EAGAIN
 * until it is. With a 32-byte SHA-256, require the staged trial to match. */
static int32_t keep(uint32_t pid, struct vm_space *space, user_ptr address, uint32_t size) {
    if ((address || size) && (!address || size != 32)) return USER_EINVAL;
    if (system_update_busy())
        return trial.keeping && update.owner == pid ? install_step() : USER_EBUSY;
    if (!trial.deadline || time_us() >= trial.deadline) {
        say("No active trial to keep");
        return USER_EINVAL;
    }
    if (!can_install()) return USER_ENODEV;
    if (update.state == USER_UPDATE_RECEIVING && update.owner != pid) return USER_EBUSY;
    uint8_t expected[32];
    if (size && !vm_copy_from_user(space, expected, address, sizeof(expected))) return USER_EFAULT;
    reset();
#ifdef PC_TRIALS
    static struct pc_image_header h;
    if (!pc_image_header(&h)) return failure(storage_failed, USER_EIO);
    if (h.header_crc != trial.crc || !staged_image_valid())
        return failure("The staged system is not the one on trial", USER_EINVAL);
    if (size) {
        uint8_t digest[32];
        if (!cache_hash(digest)) return failure(storage_failed, USER_EIO);
        if (memcmp(digest, expected, 32)) {
            say("File is not the system on trial");
            return USER_EINVAL;
        }
    }
#else
    const struct user_update_header *running = &arm_trial_current()->header;
    if (size && memcmp(expected, running->boot_sha256, 32)) {
        say("File is not the system on trial");
        return USER_EINVAL;
    }
    update.header = *running;
    if (!header_valid(&update.header) || !cache_valid(update.header.boot_sha256) ||
        !staged_image_valid())
        return failure("The staged system is not the one on trial", USER_EINVAL);
#endif
    update.owner = pid;
    trial.keeping = true;
    return install_begin();
}
#endif

#ifdef PC_TRIALS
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
#endif

/* A trial's deadline, once no write to the boot slot is under way. */
static bool trial_due(void) {
    if (!trial.deadline || system_update_busy()) return false;
    uint64_t now = time_us();
    return now >= trial.deadline && now >= trial.retry_at;
}

bool system_update_pending(void) { return pc_log_persist_pending() || trial_due(); }

void system_update_service(void) {
    if (trial_due()) {
        pc_log("trial: %u minutes are up; rebooting into the installed system", trial.minutes);
        pc_log_persist();
        const char *problem = machine_restart();
        pc_log("trial: reboot failed: %s", problem);
        say(problem);
        trial.retry_at = time_us() + 1000000;
    }
    if (pc_log_persist_pending()) pc_log_persist();
}

int32_t system_update_call(uint32_t pid, struct vm_space *space, uint32_t op, user_ptr address,
                           uint32_t size) {
    worked_at = time_us();
    switch (op) {
#ifdef TRIAL_MINUTES_MAX
        case USER_UPDATE_TRY: return address ? USER_EINVAL : try_system(pid, size);
        case USER_UPDATE_KEEP: return keep(pid, space, address, size);
#endif
#ifdef PC_TRIALS
        case USER_UPDATE_LOG:
        case USER_UPDATE_LOG_PREVIOUS:
            return read_log(space, address, size, op == USER_UPDATE_LOG_PREVIOUS);
#endif
        case USER_UPDATE_BEGIN: return begin(pid, space, address, size);
        case USER_UPDATE_WRITE: return receive(pid, space, address, size);
        case USER_UPDATE_FINISH: return address || size ? USER_EINVAL : finish(pid);
        case USER_UPDATE_CANCEL: return address || size ? USER_EINVAL : cancel(pid);
        case USER_UPDATE_RESTART:
            return address || size > 1 ? USER_EINVAL : system_update_restart(size);
        default: /* Trials and logs, where there are none. */
            return op >= USER_UPDATE_TRY && op <= USER_UPDATE_LOG_PREVIOUS ? USER_ENODEV
                                                                           : USER_EINVAL;
    }
}

void system_update_release(uint32_t pid) {
    if (!pid || update.owner != pid) return;
    /* Past the first sector, only the whole write leaves a phone that starts:
     * the service worker completes it even after Update closes. */
    if (system_update_busy()) {
        while (finish(pid) == USER_EAGAIN) continue;
        return;
    }
    (void)failure("Update closed before completion", 0);
}
