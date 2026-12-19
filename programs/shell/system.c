/* Shell's system commands, for a PC reached only over the network as much
 * as one at hand (include/user_abi.h, SYS_UPDATE): restart; on an
 * installed x64 PC, try an update file for some minutes, keep the one on
 * trial, read this start's log or the one before's, and replace SOS2's
 * UEFI loader. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sos2/system.h>
#include <sos2/terminal.h>
#include "shell.h"

enum { LOG_MAX = 256 * 1024, TRY_MINUTES = 10, FRAME_US = 17000 };

static struct user_update_info info;

/* What was printed, on the screen or over Telnet before a long call or a
 * restart: term_poll shows it once a frame's time has passed. */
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

static void restart(void) {
    say("Restarting\n");
    if (sos2_update(USER_UPDATE_RESTART, 0, 0)) report("Restart failed");
}

/* An update file, to the system's staging area: false after saying why. */
static bool send(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        term_print("Cannot open file\n");
        return false;
    }
    static unsigned char piece[USER_UPDATE_WRITE_MAX];
    bool ok = read(fd, piece, USER_UPDATE_HEADER) == USER_UPDATE_HEADER;
    if (!ok) term_print("Not an SOS2 update\n");
    else if (sos2_update(USER_UPDATE_BEGIN, piece, USER_UPDATE_HEADER)) {
        report("The system refused the file");
        ok = false;
    }
    size_t sent = USER_UPDATE_HEADER, mark = 0;
    while (ok) {
        ssize_t n = read(fd, piece, sizeof(piece));
        if (n <= 0) {
            if (n < 0) term_print("Cannot read file\n");
            ok = n == 0;
            break;
        }
        if (sos2_update(USER_UPDATE_WRITE, piece, (uint32_t)n)) {
            report("The system refused the file");
            ok = false;
            break;
        }
        sent += (size_t)n;
        if (sent >= mark + (8u << 20)) {
            mark = sent / (8u << 20) * (8u << 20);
            char text[32];
            snprintf(text, sizeof(text), "%u MiB\n", (unsigned)(sent >> 20));
            term_print(text);
        }
        term_poll();
    }
    close(fd);
    if (!ok) (void)sos2_update(USER_UPDATE_CANCEL, 0, 0);
    return ok;
}

/* KEEP until done, saying when it starts reading back. */
static void keep(void) {
    say("Installing the system on trial\n");
    bool checking = false;
    int result;
    while ((result = sos2_update(USER_UPDATE_KEEP, 0, 0)) == USER_EAGAIN) {
        if (!checking && !sos2_update(USER_UPDATE_INFO, &info, 0) &&
            info.state == USER_UPDATE_CHECKING) {
            checking = true;
            term_print("Reading it back\n");
        }
        term_poll();
    }
    report(result ? "Installing failed" : "Installed");
}

static void try_system(const char *path, const char *minutes_text) {
    long minutes = minutes_text ? strtol(minutes_text, 0, 10) : TRY_MINUTES;
    if (minutes < 1 || minutes > 1440) {
        term_print("Minutes: 1 to 1440\n");
        return;
    }
    if (!send(path)) return;
    say("Checking\n");
    if (sos2_update(USER_UPDATE_TRY, 0, (uint32_t)minutes)) {
        report("Cannot try it here");
        return;
    }
    char text[96];
    snprintf(text, sizeof(text), "The next start tries it for %ld minutes; keep it to install it\n",
             minutes);
    term_print(text);
    restart();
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

static void loader(const char *path) {
    static unsigned char file[USER_UPDATE_LOADER_MAX + 1];
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        term_print("Cannot open file\n");
        return;
    }
    size_t size = 0;
    for (ssize_t n; size < sizeof(file) && (n = read(fd, file + size, sizeof(file) - size)) > 0;)
        size += (size_t)n;
    close(fd);
    if (!size || size > USER_UPDATE_LOADER_MAX) {
        term_print("Not a loader\n");
        return;
    }
    say("Replacing the loader\n");
    if (sos2_update(USER_UPDATE_LOADER, file, (uint32_t)size)) report("Cannot replace it here");
    else report("Loader installed");
}

bool system_command(int n, char *words[]) {
    const char *cmd = words[0];
    if (n == 1 && !strcmp(cmd, "restart")) {
        restart();
    } else if ((n == 2 || n == 3) && !strcmp(cmd, "try")) {
        try_system(words[1], n == 3 ? words[2] : 0);
    } else if (n == 1 && !strcmp(cmd, "keep")) {
        keep();
    } else if (n <= 2 && !strcmp(cmd, "log") && (n == 1 || !strcmp(words[1], "prev"))) {
        show_log(n == 2);
    } else if (n == 2 && !strcmp(cmd, "loader")) {
        loader(words[1]);
    } else {
        return false;
    }
    return true;
}
