/* TinyCC compiles and links C apps against the local SDK runtime. */
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sos2/terminal.h>
#include "app.h"
#include "libtcc.h"

static void diagnostic(void *context, const char *message) {
    (void)context;
    term_print(message);
    term_putchar('\n');
}

static TCCState *compiler(void) {
    TCCState *cc = tcc_new();
    if (!cc) {
        term_print("Cannot start TinyCC\n");
        return NULL;
    }
    tcc_set_error_func(cc, NULL, diagnostic);
    /* The same ABI and feature switches as the host SDK. TinyCC's default
     * predefined symbols assume Unix and omit Newlib's integer type hints. */
    tcc_set_options(cc, "-nostdlib -nostdinc -static -U__unix__ -U__unix -Uunix "
                        "-I/lib/tcc/include -I/lib/tcc/newlib -include sos2/features.h");
    tcc_define_symbol(cc, "__INTPTR_TYPE__", sizeof(void *) == 8 ? "long" : "int");
    tcc_define_symbol(cc, "__INT32_TYPE__", "int");
    /* Newlib's GNU basename prototype uses this GCC helper. ELF symbols
     * on the SOS2 targets have no leading underscore. */
    tcc_define_symbol(cc, "__ASMNAME(name)", "name");
    return cc;
}

/* Compile the entry first, then all other C files alongside it. Header
 * files participate through the normal #include mechanism. */
static int add_sources(TCCState *cc, const char *source) {
    char folder[USER_PATH_MAX + 1];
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

int link_c(const char *source, const char *output) {
    static const struct { const char *name; uintptr_t address; } exports[] = {
#include "exports.inc"
    };
    TCCState *cc = compiler();
    if (!cc) return -1;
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
        for (size_t i = 0; i < sizeof(exports) / sizeof(exports[0]); ++i)
            tcc_add_symbol(cc, exports[i].name, (const void *)exports[i].address);
        failed = tcc_output_file(cc, output);
    }
    tcc_delete(cc);
    if (failed) term_print("Build failed\n");
    return failed;
}
