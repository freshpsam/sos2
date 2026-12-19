/* TinyCC compiles and links C apps against the local SDK runtime. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sos2/system.h>
#include "app.h"
#include "libtcc.h"

/* libtcc calls this in place of open. An agent-generated #include can
 * name an absolute path, or use .. or macros. Enforce the boundary on
 * the resolved compiler input, not by inspecting C source text. */
static const char *agent_source;

/* TinyCC emits .text at APP_PAYLOAD. Remember expression offsets until
 * this test ends, including a line-zero marker just past each function.
 * Limit the map independently of source size. If it fills, omit locations
 * beyond the last known interval. */
struct source_line {
    unsigned offset, line;
    char file[64], function[48];
};

void shell_tcc_line(void *context, const char *path, const char *function, int line, int offset) {
    struct build_log *log = context;
    if (!log || offset < 0) return;
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    if (log->line_count) {
        struct source_line *last = &log->lines[log->line_count - 1];
        if (last->line == (unsigned)line && !strcmp(last->file, name) &&
            !strcmp(last->function, function)) return;
    }
    if (log->line_count == log->line_capacity) {
        if (log->line_capacity >= 4096) return;
        unsigned capacity = log->line_capacity ? 2 * log->line_capacity : 64;
        struct source_line *lines = realloc(log->lines, capacity * sizeof(*lines));
        if (!lines) return;
        log->lines = lines;
        log->line_capacity = capacity;
    }
    struct source_line *entry = &log->lines[log->line_count++];
    entry->offset = (unsigned)offset;
    entry->line = (unsigned)line;
    snprintf(entry->file, sizeof(entry->file), "%.63s", name);
    snprintf(entry->function, sizeof(entry->function), "%.47s", function);
}

void describe_pc(struct build_log *log, user_ptr pc) {
    if (!log || pc < APP_PAYLOAD) return;
    for (unsigned i = 1; i < log->line_count; ++i) {
        const struct source_line *at = &log->lines[i - 1];
        if (!at->line || pc - APP_PAYLOAD < at->offset ||
            pc - APP_PAYLOAD >= log->lines[i].offset) continue;
        char location[160];
        snprintf(location, sizeof(location), "  near %s:%u in %s\n", at->file, at->line, at->function);
        build_print(log, location);
        break;
    }
}

int shell_tcc_open(const char *path, int flags, ...) {
    if (agent_source && (flags & O_ACCMODE) == O_RDONLY) {
        char name[USER_PATH_MAX + 1];
        size_t root = strrchr(agent_source, '/') - agent_source + 1;
        if (sos2_path_absolute(path, name) ||
            (strncmp(name, agent_source, root) && strncmp(name, "/lib/tcc/", 9))) {
            errno = EACCES;
            return -1;
        }
    }
    return open(path, flags, 0666);
}

static void diagnostic(void *context, const char *message) {
    build_print(context, message);
    build_print(context, "\n");
}

static TCCState *compiler(struct build_log *log) {
    TCCState *cc = tcc_new();
    if (!cc) {
        build_print(log, "Cannot start TinyCC\n");
        return NULL;
    }
    tcc_set_error_func(cc, log, diagnostic);
    /* The same ABI and feature switches as the host SDK. TinyCC's default
     * predefined symbols assume Unix and omit Newlib's integer type hints. */
    tcc_set_options(cc, "-nostdlib -nostdinc -static -U__unix__ -U__unix -Uunix "
                        "-I/lib/tcc/include -I/lib/tcc/newlib -include sos2/features.h");
    const char *i64 = sizeof(long) == 8 ? "long" : "long long";
    const char *u64 = sizeof(long) == 8 ? "unsigned long" : "unsigned long long";
    tcc_define_symbol(cc, "__INTPTR_TYPE__", sizeof(void *) == 8 ? "long" : "int");
    tcc_define_symbol(cc, "__UINTPTR_TYPE__", sizeof(void *) == 8 ? "unsigned long" : "unsigned int");
    tcc_define_symbol(cc, "__INT8_TYPE__", "signed char");
    tcc_define_symbol(cc, "__UINT8_TYPE__", "unsigned char");
    tcc_define_symbol(cc, "__INT16_TYPE__", "short");
    tcc_define_symbol(cc, "__UINT16_TYPE__", "unsigned short");
    tcc_define_symbol(cc, "__INT32_TYPE__", "int");
    tcc_define_symbol(cc, "__UINT32_TYPE__", "unsigned int");
    tcc_define_symbol(cc, "__INT64_TYPE__", i64);
    tcc_define_symbol(cc, "__UINT64_TYPE__", u64);
    tcc_define_symbol(cc, "__INT_LEAST8_TYPE__", "signed char");
    tcc_define_symbol(cc, "__UINT_LEAST8_TYPE__", "unsigned char");
    tcc_define_symbol(cc, "__INT_LEAST16_TYPE__", "short");
    tcc_define_symbol(cc, "__UINT_LEAST16_TYPE__", "unsigned short");
    tcc_define_symbol(cc, "__INT_LEAST32_TYPE__", "int");
    tcc_define_symbol(cc, "__UINT_LEAST32_TYPE__", "unsigned int");
    tcc_define_symbol(cc, "__INT_LEAST64_TYPE__", i64);
    tcc_define_symbol(cc, "__UINT_LEAST64_TYPE__", u64);
    tcc_define_symbol(cc, "__INT_FAST8_TYPE__", "signed char");
    tcc_define_symbol(cc, "__UINT_FAST8_TYPE__", "unsigned char");
    tcc_define_symbol(cc, "__INT_FAST16_TYPE__", "short");
    tcc_define_symbol(cc, "__UINT_FAST16_TYPE__", "unsigned short");
    tcc_define_symbol(cc, "__INT_FAST32_TYPE__", "int");
    tcc_define_symbol(cc, "__UINT_FAST32_TYPE__", "unsigned int");
    tcc_define_symbol(cc, "__INT_FAST64_TYPE__", i64);
    tcc_define_symbol(cc, "__UINT_FAST64_TYPE__", u64);
    /* Newlib's GNU basename prototype uses this GCC helper. ELF symbols
     * on the SOS2 targets have no leading underscore. */
    tcc_define_symbol(cc, "__ASMNAME(name)", "name");
    return cc;
}

/* Compile the entry first, then all other C files alongside it. Header
 * files participate through the normal #include mechanism. */
static int add_sources(TCCState *cc, const char *source) {
    char folder[USER_PATH_MAX + 1];
    if (strlen(source) >= sizeof(folder)) return -1;
    strcpy(folder, source);
    char *slash = strrchr(folder, '/');
    if (!slash) return -1;
    *slash = 0;
    if (tcc_add_include_path(cc, folder) || tcc_add_file(cc, source)) return -1;
    DIR *dir = opendir(folder);
    if (!dir) return -1;
    int failed = 0;
    while (!failed) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            failed = errno != 0;
            break;
        }
        const char *ext = strrchr(entry->d_name, '.');
        if (entry->d_type == DT_DIR || !ext || strcmp(ext, ".c") || !strcmp(entry->d_name, slash + 1))
            continue;
        char path[USER_PATH_MAX + 1];
        failed = snprintf(path, sizeof(path), "%s/%s", folder, entry->d_name) >= (int)sizeof(path) ||
                 tcc_add_file(cc, path);
    }
    closedir(dir);
    return failed;
}

int link_c(const char *source, const char *output, struct build_log *log) {
    static const struct { const char *name; uintptr_t address; } exports[] = {
#include "exports.inc"
    };
    TCCState *cc = compiler(log);
    if (!cc) return -1;
    agent_source = log ? source : NULL;
    char options[96];
    snprintf(options, sizeof(options), "-Wl,-Ttext=%llx,-section-alignment=1000",
             (unsigned long long)APP_PAYLOAD);
    tcc_set_options(cc, options);
    /* The SDK calls this first function after initializing the process.
     * Compile it as a separate translation unit so either form of main works. */
    int failed = tcc_set_output_type(cc, TCC_OUTPUT_EXE) ||
        tcc_compile_string(cc, "extern int main(); int _start(int n, char **v) { return main(n,v); }") ||
        add_sources(cc, source);
    if (!failed) {
        for (size_t i = 0; !failed && i < sizeof(exports) / sizeof(exports[0]); ++i)
            failed = tcc_add_symbol(cc, exports[i].name, (const void *)exports[i].address) < 0;
        if (!failed) failed = tcc_output_file(cc, output);
    }
    tcc_delete(cc);
    agent_source = NULL;
    if (failed) build_print(log, "Build failed\n");
    return failed;
}
