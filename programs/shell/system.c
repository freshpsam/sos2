/* Shell can reboot any device, install or try a system update on an
 * installed device, and read the current or previous boot log on a PC
 * (sdk/include/user_abi.h, SYS_UPDATE). */
#include <mbedtls/sha256.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sos2/system.h>
#include <sos2/terminal.h>
#include "shell.h"

enum { LOG_MAX = 256 * 1024, FRAME_US = 17000 };

static struct user_update_info info;
static unsigned char piece[USER_UPDATE_WRITE_MAX];

/* Wait one frame so term_poll can show the message on screen or over
 * Telnet before a long call or a reboot. */
static void say(const char *text) {
    term_print(text);
    usleep(FRAME_US);
    term_poll();
}

/* The system's message, or what went wrong without one. */
static void report(const char *otherwise) {
    if (!sos2_update(USER_UPDATE_INFO, &info, 0) && info.message[0]) otherwise = info.message;
    term_print(otherwise);
    term_putchar('\n');
}

static void reboot(void) {
    say("Rebooting\n");
    if (sos2_update(USER_UPDATE_RESTART, 0, 0)) report("Reboot failed");
}

static ssize_t read_full(int fd, unsigned char *out, size_t size) {
    size_t done = 0;
    while (done < size) {
        ssize_t n = read(fd, out + done, size - done);
        if (n < 0) return -1;
        if (!n) break;
        done += (size_t)n;
    }
    return (ssize_t)done;
}

/* Opens an update file and reads its header into piece: -1 after saying why not. */
static int open_update(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        term_print("Cannot open file\n");
        return -1;
    }
    ssize_t n = read_full(fd, piece, USER_UPDATE_HEADER);
    if (n == USER_UPDATE_HEADER) return fd;
    term_print(n < 0 ? "Cannot read file\n" : "Not an SOS2 update\n");
    close(fd);
    return -1;
}

/* n more bytes are done: says how many every 8 MiB. */
static void progress(size_t *done, ssize_t n) {
    enum { STEP = 8 << 20 };
    size_t before = *done;
    *done += (size_t)n;
    if (*done / STEP != before / STEP) {
        char text[32];
        snprintf(text, sizeof(text), "%u MiB\n", (unsigned)(*done >> 20));
        term_print(text);
    }
    term_poll();
}

/* Checks an update file and hashes its boot image for KEEP: false after saying why not. */
static bool hash_update(const char *path, uint8_t digest[32]) {
    int fd = open_update(path);
    if (fd < 0) return false;
    struct user_update_header h;
    memcpy(&h, piece, sizeof(h));
    const char *wrong = user_update_valid(&h) ? 0 : "Not an SOS2 update\n";
    for (size_t i = sizeof(h); i < USER_UPDATE_HEADER; ++i)
        if (piece[i]) wrong = "Not an SOS2 update\n";
    if (!wrong && memcmp(h.board, info.board, sizeof(h.board)))
        wrong = "Not an SOS2 update for this device\n";

    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    if (!wrong && mbedtls_sha256_starts(&ctx, 0)) wrong = "Cannot check file\n";
    size_t got = 0;
    ssize_t n;
    while (!wrong && (n = read(fd, piece, sizeof(piece)))) {
        if (n < 0) wrong = "Cannot read file\n";
        else if ((size_t)n > h.boot_size - got) wrong = "Not an SOS2 update\n";
        else if (mbedtls_sha256_update(&ctx, piece, (size_t)n)) wrong = "Cannot check file\n";
        else progress(&got, n);
    }
    close(fd);
    if (!wrong && got != h.boot_size) wrong = "Not an SOS2 update\n";
    if (!wrong && mbedtls_sha256_finish(&ctx, digest)) wrong = "Cannot check file\n";
    if (!wrong && memcmp(digest, h.boot_sha256, 32))
        wrong = "Boot image does not match its SHA-256\n";
    mbedtls_sha256_free(&ctx);
    if (wrong) term_print(wrong);
    return !wrong;
}

/* An update file, to the system's staging area: false after saying why. */
static bool send(const char *path) {
    int fd = open_update(path);
    if (fd < 0) return false;
    int result = sos2_update(USER_UPDATE_BEGIN, piece, USER_UPDATE_HEADER);
    size_t sent = USER_UPDATE_HEADER;
    ssize_t n = 0;
    while (!result && (n = read(fd, piece, sizeof(piece))) > 0) {
        result = sos2_update(USER_UPDATE_WRITE, piece, (uint32_t)n);
        if (!result) progress(&sent, n);
    }
    close(fd);
    if (n < 0) term_print("Cannot read file\n");
    else if (result == USER_ENODEV && sent == USER_UPDATE_HEADER && !n)
        term_print("Cannot install here\n");
    else if (result) report("The system refused the file");
    if (n < 0 || result) (void)sos2_update(USER_UPDATE_CANCEL, 0, 0);
    return n == 0 && !result;
}

/* Poll FINISH or KEEP until done, saying when writing and readback begin. */
static void install_loop(unsigned op, void *data, uint32_t size) {
    bool writing = false, checking = false;
    int result;
    while ((result = sos2_update(op, data, size)) == USER_EAGAIN) {
        if (!sos2_update(USER_UPDATE_INFO, &info, 0)) {
            if (!writing && info.state == USER_UPDATE_WRITING) {
                writing = true;
                term_print(op == USER_UPDATE_KEEP ? "Installing the system on trial\n"
                                                  : "Installing\n");
            }
            if (!checking && info.state == USER_UPDATE_CHECKING) {
                checking = true;
                term_print("Reading it back\n");
            }
        }
        term_poll();
    }
    report(result ? "Installing failed" : "Installed");
}

static void install_system(const char *path) {
    if (sos2_update(USER_UPDATE_INFO, &info, 0)) {
        term_print("Cannot read update status\n");
        return;
    }
    if (info.flags & USER_UPDATE_TRIAL) {
        say("Checking\n");
        uint8_t digest[32];
        if (!hash_update(path, digest)) return;
        install_loop(USER_UPDATE_KEEP, digest, sizeof(digest));
        return;
    }
    if (!send(path)) return;
    say("Checking\n");
    install_loop(USER_UPDATE_FINISH, 0, 0);
}

static void try_system(const char *path, const char *minutes_text) {
    char *end = 0;
    long minutes = strtol(minutes_text, &end, 10);
    if (minutes_text[0] < '0' || minutes_text[0] > '9' || *end || minutes < 1 || minutes > 1440) {
        term_print("Minutes: 1 to 1440\n");
        return;
    }
    if (!send(path)) return;
    say("Checking\n");
    int result = sos2_update(USER_UPDATE_TRY, 0, (uint32_t)minutes);
    if (result) {
        if (result == USER_ENODEV) {
            (void)sos2_update(USER_UPDATE_CANCEL, 0, 0);
            term_print("Cannot try it here\n");
        } else {
            report("Cannot try it here");
        }
        return;
    }
    char text[96];
    snprintf(text, sizeof(text),
             "The next start tries it for %ld minutes; run kernel FILE to keep it\n", minutes);
    term_print(text);
    reboot();
}

static void show_kernel(void) {
    if (!sos2_update(USER_UPDATE_INFO, &info, 0)) {
        term_print("Running ");
        term_print(info.release[0] ? info.release : "(unknown)");
        if (info.flags & USER_UPDATE_TRIAL) term_print(" (trial)");
        else if (info.flags & USER_UPDATE_RESTART_DUE)
            term_print(" (restart to use installed update)");
        term_putchar('\n');
    }
    term_print("kernel FILE [MIN]  Install FILE, or try it for MIN minutes\n");
}

/* This start's log, or the one before's, to the terminal. */
static void show_log(bool previous) {
    char *text = malloc(LOG_MAX);
    if (!text) {
        term_print("Out of memory\n");
        return;
    }
    int n = sos2_update(previous ? USER_UPDATE_LOG_PREVIOUS : USER_UPDATE_LOG, text, LOG_MAX);
    if (n < 0) {
        term_print(n == USER_ENODEV ? "No boot log here\n"
                   : previous      ? "No log from the start before\n"
                                   : "Cannot read the log\n");
    } else {
        for (int i = 0; i < n; ++i) term_putchar(text[i]);
    }
    free(text);
}

bool system_command(int n, char *words[]) {
    const char *cmd = words[0];
    if (n == 1 && !strcmp(cmd, "reboot")) {
        reboot();
    } else if (n == 1 && !strcmp(cmd, "kernel")) {
        show_kernel();
    } else if (n == 2 && !strcmp(cmd, "kernel")) {
        install_system(words[1]);
    } else if (n == 3 && !strcmp(cmd, "kernel")) {
        try_system(words[1], words[2]);
    } else if (n <= 2 && !strcmp(cmd, "log") && (n == 1 || !strcmp(words[1], "prev"))) {
        show_log(n == 2);
    } else {
        return false;
    }
    return true;
}
