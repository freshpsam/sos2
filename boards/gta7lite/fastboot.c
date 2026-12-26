#include "gta7lite.h"
#include "usb/fastboot.h"
#include "machine.h"
#include "process/kernel_io.h"
#include "platform.h"
#include "storage/storage.h"
#include "system/update.h"

/* The tablet's own side of fastboot (kernel/usb/fastboot.c) over usb.c:
 *   fastboot getvar all            the board and the running release
 *   fastboot flash boot flash-boot.img   the installed system's image
 *   fastboot reboot
 *   fastboot reboot bootloader     Samsung's download mode, for Heimdall
 * A download is staged in cache until flash writes it through the same
 * service as Update (kernel/system/update.c). In a CPU 0 panic's loop
 * (kernel/platform.c) the service worker cannot be resumed: there a flash
 * needs it idle. Nothing restarts while a system update is being written. */

enum { TEXT = 59 }; /* a reply's text */

static bool quiet;
static uint64_t progress_at;

static const char *variable(const char *name) {
    static char text[TEXT + 1];
    if (!strcmp(name, "is-userspace") || !strcmp(name, "has-slot:boot") ||
        !strcmp(name, "is-logical:boot"))
        return "no";
    if (!strcmp(name, "partition-type:boot")) return "raw";
    uint32_t bytes = (uint32_t)storage_sectors(SYSTEM_BOOT) * 512;
    if (!bytes) return 0; /* not the installed system */
    if (!strcmp(name, "max-download-size")) bytes = SYSTEM_BOOT_LIMIT; /* fits (storage_init) */
    else if (strcmp(name, "partition-size:boot")) return 0;
    hex_digits(stpcpy(text, "0x"), bytes, 8);
    return text;
}

static const char *const variables[] = {"is-userspace", "max-download-size",
                                        "partition-size:boot", 0};

/* No eMMC transfer may be cut into: the service worker's job finishes first,
 * within 10 s, or after a panic must not be running at all. */
static bool storage_free(void) {
    if (fastboot_stopped()) return !kernel_io_busy();
    for (uint64_t start = time_us(); kernel_io_busy(); kernel_io_step()) {
        gta7lite_watchdog_feed();
        if (time_us() - start >= 10000000) return false;
    }
    return true;
}

/* download:SIZE, eight hex digits: claim the staging area, reply DATA, then receive the image.
 * The service worker's job (an app's removal, say) finishes first, so that
 * it cannot end the update's state under the download. */
static void download(const char *hex) {
    uint32_t size = 0;
    unsigned digits = 0;
    for (; hex[digits]; ++digits) {
        char c = hex[digits];
        unsigned v = c >= '0' && c <= '9'   ? (unsigned)(c - '0')
                     : c >= 'a' && c <= 'f' ? (unsigned)(c - 'a' + 10)
                     : c >= 'A' && c <= 'F' ? (unsigned)(c - 'A' + 10)
                                            : 16;
        if (v == 16 || digits == 8) break;
        size = size << 4 | v;
    }
    if (digits != 8 || hex[digits]) {
        (void)fastboot_reply("FAIL", "download needs eight hex digits");
        return;
    }
    if (!storage_free()) {
        (void)fastboot_reply("FAIL", "storage is busy; restart and try again");
        return;
    }
    const char *error = system_update_boot_begin(size);
    if (error) {
        (void)fastboot_reply("FAIL", error);
        return;
    }
    char data[9];
    hex_digits(data, size, 8);
    if (!fastboot_reply("DATA", data)) {
        system_update_boot_abandon();
        return;
    }
    error = system_update_boot_receive(gta7lite_usb_read);
    (void)fastboot_reply(error ? "FAIL" : "OKAY", error ? error : "");
}

/* A line a second while the image is written and read back; none once the
 * host stops reading, which does not stop the install. */
static void progress(uint32_t done, uint32_t total, bool checking) {
    gta7lite_watchdog_feed();
    uint64_t now = time_us();
    if (quiet || now - progress_at < 1000000) return;
    progress_at = now;
    char line[TEXT + 1];
    char *p = stpcpy(line, checking ? "checking " : "writing ");
    p = decimal(p, done >> 20);
    p = stpcpy(p, " of ");
    p = decimal(p, (total + (1u << 20) - 1) >> 20);
    stpcpy(p, " MiB");
    quiet = !fastboot_reply("INFO", line);
}

/* A download that flash does not write is released, whatever stopped it. */
static void flash(const char *partition) {
    const char *error = strcmp(partition, "boot") ? "only boot can be flashed"
                        : !storage_free()         ? "storage is busy; restart and try again"
                                                  : 0;
    if (!error) {
        quiet = false;
        progress_at = time_us();
        error = system_update_boot_install(progress);
    }
    (void)fastboot_reply(error ? "FAIL" : "OKAY", error ? error : "");
    if (error) system_update_boot_abandon();
}

/* A command other than flash after a download (fastboot boot, say) leaves
 * the download unwritten: it is released. */
static bool command(const char *command) {
    if (fastboot_starts(command, "download:")) download(command + 9);
    else if (fastboot_starts(command, "flash:")) flash(command + 6);
    else {
        system_update_boot_abandon();
        return false;
    }
    return true;
}

static const char *can_restart(bool download) {
    return download && !gta7lite_download_mode_available() ? "no download mode on this boot" : 0;
}

static void restart(bool download) {
    gta7lite_usb_drain();
    if (fastboot_stopped()) {
        if (download && !gta7lite_download_mode(true)) return;
        (void)machine_restart();
        if (download) (void)gta7lite_download_mode(false);
        return;
    }
    (void)system_update_restart(download);
}

static const struct fastboot_device device = {.send = gta7lite_usb_send,
                                              .product = "gta7lite",
                                              .name = "SOS2 tablet",
                                              .variable = variable,
                                              .variables = variables,
                                              .command = command,
                                              .can_restart = can_restart,
                                              .restart = restart};

void gta7lite_fastboot_init(void) { fastboot_init(&device); }
