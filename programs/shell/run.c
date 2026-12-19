/* Shell drives a single asynchronous child. It keeps pumping its own
 * terminal while the kernel loads, runs and reaps the app. */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sos2/system.h>
#include <sos2/terminal.h>
#include "app.h"

/* The capture is bytes. Keep valid UTF-8 for the model, but never send
 * escape sequences to a terminal or malformed text in a JSON request. */
static void print_output(struct build_log *log, const char *data, unsigned size) {
    unsigned char bytes[USER_RUN_OUTPUT_MAX + 1];
    memcpy(bytes, data, size);
    for (unsigned i = 0; i < size;) {
        unsigned char c = bytes[i];
        if (c < 128) {
            if ((c < ' ' && c != '\n' && c != '\t') || c == 127) bytes[i] = ' ';
            ++i;
            continue;
        }
        unsigned n = c < 0xc2 || c > 0xf4 ? 0 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
        bool ok = n && n <= size - i;
        for (unsigned j = 1; ok && j < n; ++j) ok = (bytes[i + j] & 0xc0) == 0x80;
        if (ok) {
            unsigned char second = bytes[i + 1];
            ok = !(c == 0xe0 && second < 0xa0) && !(c == 0xed && second >= 0xa0) &&
                 !(c == 0xf0 && second < 0x90) && !(c == 0xf4 && second >= 0x90);
        }
        if (ok) i += n;
        else bytes[i++] = '?';
    }
    bytes[size] = 0;
    build_print(log, (const char *)bytes);
    if (size && bytes[size - 1] != '\n') build_print(log, "\n");
}

static bool report(struct build_log *log, const struct user_run_result *out) {
    char message[160];
    bool ok = false;
    switch (out->reason) {
        case USER_RUN_EXITED:
            ok = !out->status;
            snprintf(message, sizeof(message), "Exited with status %ld\n", (long)out->status);
            break;
        case USER_RUN_FAULT:
            if (out->vector == 3 || out->vector == 4)
                snprintf(message, sizeof(message), "%s fault at PC %p, address %p\n",
                         out->vector == 3 ? "Instruction" : "Memory", (void *)out->pc,
                         (void *)out->address);
            else snprintf(message, sizeof(message), "CPU fault at PC %p\n", (void *)out->pc);
            break;
        case USER_RUN_TIMEOUT: strcpy(message, "Timed out after 3 seconds\n"); break;
        case USER_RUN_GRAPHICS:
            ok = true;
            strcpy(message, "Graphics active at 3 seconds. Stopped after startup test.\n");
            break;
        case USER_RUN_CANCELLED: strcpy(message, "Run cancelled\n"); break;
        default: strcpy(message, "Could not load test program\n"); break;
    }
    build_print(log, message);
    if (out->reason == USER_RUN_FAULT) describe_pc(log, out->pc);
    if (out->frames) {
        snprintf(message, sizeof(message), "Offscreen frames: %u\n", (unsigned)out->frames);
        build_print(log, message);
    }
    if (out->size) {
        build_print(log, "Output:\n");
        unsigned first = out->truncated ? USER_RUN_OUTPUT_MAX - USER_RUN_TAIL : out->size;
        print_output(log, out->output, first);
        if (out->truncated) {
            build_print(log, "[output truncated]\n");
            print_output(log, out->output + first, USER_RUN_TAIL);
        }
    }
    return ok;
}

bool test_app(const char *id, const char *image, const uint8_t digest[32],
              const char *input, struct build_log *log) {
    /* Reserve room for runtime diagnostics even with many compiler warnings. */
    if (log && log->used > 8192) {
        log->used = 8192;
        build_print(log, "\n[compiler output truncated]\n");
    }
    build_print(log, "Build succeeded.\n");
    if (log) log->tested = true;
    struct user_run_request request = {0};
    const char *name = strrchr(image, '/') + 1;
    if (strlen(input) > sizeof(request.input) || strlen(name) >= sizeof(request.file)) {
        build_print(log, "Invalid test input or image name\n");
        return false;
    }
    strcpy(request.id, id);
    strcpy(request.file, name);
    memcpy(request.sha256, digest, sizeof(request.sha256));
    request.size = strlen(input);
    memcpy(request.input, input, request.size);
    term_poll();
    if (term_stop) {
        build_print(log, "Run cancelled\n");
        return false;
    }
    int status = sos2_app_run(log && log->interactive ? USER_RUN_START_UI : USER_RUN_START,
                              &request);
    if (status < 0) {
        char message[64];
        snprintf(message, sizeof(message), "Cannot start test (%d)\n", status);
        build_print(log, message);
        return false;
    }
    term_print("Running test...\n");
    struct user_run_result result;
    bool cancelled = false, ui_ok = true;
    for (;;) {
        term_poll();
        if (term_stop && !cancelled) {
            sos2_app_run(USER_RUN_CANCEL, NULL);
            cancelled = true;
        }
        if (log && log->ui && !cancelled && ui_ok) {
            struct user_run_state state;
            status = sos2_app_run(USER_RUN_STATE, &state);
            if (status < 0) {
                build_print(log, "Cannot inspect test surface\n");
                ui_ok = false;
            } else {
                ui_ok = ui_step(log, &state, status == 1);
                if (!status) {
                    usleep(10000);
                    continue;
                }
            }
        }
        status = sos2_app_run(USER_RUN_POLL, &result);
        if (status) break;
        usleep(10000);
    }
    if (status < 0) {
        build_print(log, "Cannot collect test result\n");
        return false;
    }
    return report(log, &result) && !cancelled && ui_ok;
}
