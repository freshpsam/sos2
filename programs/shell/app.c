/* Attach the project to the runtime and publish ordinary files in bin. */
#define MBEDTLS_CONFIG_FILE <sos2/mbedtls_config.h>
#include <mbedtls/sha256.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sos2/system.h>
#include <sos2/terminal.h>
#include "app.h"
#include "shell.h"
#include "boot/elf.h"
#include "rabbit2.h"

#ifdef __LP64__
typedef struct elf64_header Header;
typedef struct elf64_program_header Segment;
#else
typedef struct elf32_header Header;
typedef struct elf32_program_header Segment;
#endif

enum { PAGE = 4096 };

static unsigned char *read_image(const char *path, size_t *size) {
    struct stat st;
    if (stat(path, &st) || st.st_size < (off_t)sizeof(Header) ||
        (size_t)st.st_size > USER_IMAGE_END - USER_IMAGE_BASE) return NULL;
    *size = st.st_size;
    unsigned char *data = malloc(*size);
    if (!data) return NULL;
    FILE *file = fopen(path, "rb");
    size_t n = file ? fread(data, 1, *size, file) : 0;
    if (file) fclose(file);
    if (n == *size) return data;
    free(data);
    return NULL;
}

void build_print(struct build_log *log, const char *text) {
    if (!log) {
        term_print(text);
        return;
    }
    size_t remaining = sizeof(log->text) - log->used - 1;
    size_t n = strnlen(text, remaining);
    memcpy(log->text + log->used, text, n);
    log->used += n;
    log->text[log->used] = 0;
}

static unsigned char *compile(const char *source, size_t *size, struct build_log *log) {
    char path[] = "/tmp/.link-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) {
        build_print(log, "Cannot create temporary file\n");
        return NULL;
    }
    close(fd);
    unsigned char *image = NULL;
    if (!link_c(source, path, log)) {
        image = read_image(path, size);
        if (!image) build_print(log, "Cannot read linked program\n");
    }
    unlink(path);
    return image;
}

static Segment *segments(Header *h, size_t size, unsigned extra) {
    if (size < sizeof(*h) || h->type != 2 || h->machine != USER_ABI_MACHINE ||
        h->phentsize != sizeof(Segment) || extra > 8 || h->phnum > 8 - extra ||
        h->phoff != sizeof(*h) || size - sizeof(*h) < (size_t)(h->phnum + extra) * sizeof(Segment))
        return NULL;
    return (Segment *)(h + 1);
}

static bool range_overlaps(const Segment *existing, unsigned count, uint64_t start, uint64_t end) {
    for (unsigned i = 0; i < count; ++i) {
        if (existing[i].type != 1 || !existing[i].memsz) continue;
        uint64_t a = existing[i].vaddr & ~(uint64_t)(PAGE - 1);
        uint64_t b = (existing[i].vaddr + existing[i].memsz + PAGE - 1) & ~(uint64_t)(PAGE - 1);
        if (start < b && a < end) return true;
    }
    return false;
}

/* The SDK runtime supplies the real process entry and TLS. Extend its ELF
 * program table in the first page. TinyCC can map part of the same file
 * page twice, once RX and once RW. Round each mapping down to a full page
 * as required by the kernel, without changing any relocated address. */
static bool attach(Header *runtime, size_t offset, void *payload, size_t size, bool rabbit2) {
    Segment *out = segments(runtime, offset, 2);
    if (!out || sizeof(*runtime) + (size_t)(runtime->phnum + 2) * sizeof(Segment) > PAGE)
        return false;
    if (rabbit2) {
        if (!size || size > USER_IMAGE_END - APP_PAYLOAD) return false;
        uint64_t end = ((uint64_t)APP_PAYLOAD + size + PAGE - 1) & ~(uint64_t)(PAGE - 1);
        if (end > USER_IMAGE_END || range_overlaps(out, runtime->phnum, APP_PAYLOAD, end))
            return false;
        out[runtime->phnum++] = (Segment){.type = 1, .flags = 4, .align = PAGE, .offset = offset,
            .vaddr = APP_PAYLOAD, .paddr = APP_PAYLOAD, .filesz = size, .memsz = size};
        return true;
    }
    Header *app = payload;
    Segment *input = segments(app, size, 0);
    if (!input || app->entry != APP_PAYLOAD || app->phnum != 2) return false;
    for (unsigned i = 0; i < app->phnum; ++i) {
        Segment s = input[i];
        if (!s.memsz) continue;
        if (s.type != 1 || s.filesz > s.memsz || s.offset > size || s.filesz > size - s.offset ||
            s.vaddr < APP_PAYLOAD || s.vaddr >= USER_IMAGE_END ||
            s.memsz > USER_IMAGE_END - s.vaddr || (s.offset ^ s.vaddr) % PAGE)
            return false;
        unsigned pad = s.offset % PAGE;
        s.vaddr -= pad;
        s.paddr = s.vaddr;
        s.offset += offset - pad;
        s.filesz += pad;
        s.memsz += pad;
        if (s.memsz > USER_IMAGE_END - s.vaddr) return false;
        uint64_t end = ((uint64_t)s.vaddr + s.memsz + PAGE - 1) & ~(uint64_t)(PAGE - 1);
        if (end > USER_IMAGE_END || range_overlaps(out, runtime->phnum, s.vaddr, end))
            return false;
        s.align = PAGE;
        out[runtime->phnum++] = s;
    }
    return true;
}

/* Leave the executable in place until the last rename. Keep the old
 * launcher alongside it until both new files have their final names. */
static bool install_pair(const char *program, const char *executable,
                         const char *launcher, const char *metadata) {
    char previous[USER_PATH_MAX + 1];
    struct stat st;
    bool replace = !stat(launcher, &st);
    if (replace) {
        if (!S_ISREG(st.st_mode) || !stage_file(launcher, previous, "", 0)) return false;
        if (rename(launcher, previous)) {
            unlink(previous);
            return false;
        }
    } else if (errno != ENOENT) return false;

    bool installed = !rename(metadata, launcher);
    if (installed && !rename(executable, program)) {
        if (replace) unlink(previous);
        return true;
    }
    if (replace) {
        if (rename(previous, launcher)) {
            term_print("Previous launcher saved in ");
            term_print(previous);
            term_putchar('\n');
        }
    } else if (installed) unlink(launcher);
    return false;
}

static bool publish(const char *id, const struct app_launcher *label,
                    unsigned char *image, size_t size, enum build_mode mode,
                    const char *input, struct build_log *log) {
    struct app_footer footer = {.abi = USER_ABI_VERSION};
    if (mbedtls_sha256(image, size, footer.sha256, 0)) goto failed;
    memcpy(image + size, &footer, sizeof(footer));
    char program[64], launcher[64];
    char data[sizeof("program\n\n") + APP_NAME_MAX + sizeof(label->pixels)];
    char executable[USER_PATH_MAX + 1], metadata[USER_PATH_MAX + 1];
    snprintf(program, sizeof(program), "/apps/%s/bin", id);
    if (mkdir(program, 0755) && errno != EEXIST) goto failed;
    snprintf(program, sizeof(program), "/apps/%s/bin/program", id);
    snprintf(launcher, sizeof(launcher), "/apps/%s/bin/launcher", id);
    size_t bytes = snprintf(data, sizeof(data), "program\n%s\n", label->name);
    if (label->icon) {
        data[bytes++] = label->icon;
        data[bytes++] = '\n';
    } else {
        memcpy(data + bytes, label->pixels, sizeof(label->pixels));
        bytes += sizeof(label->pixels);
    }
    if (!stage_file(program, executable, image, size + sizeof(footer))) goto failed;
    /* Run the exact image that would be installed. The old launcher and
     * program stay untouched through a fault, cancellation or retry. */
    if (mode != INSTALL_ONLY) {
        bool ok = test_app(id, executable, footer.sha256, input, log);
        if (!ok || mode == TEST_ONLY) {
            unlink(executable);
            return ok;
        }
    }
    if (stage_file(launcher, metadata, data, bytes)) {
        if (install_pair(program, executable, launcher, metadata)) return true;
        unlink(metadata);
    }
    unlink(executable);
failed:
    build_print(log, "Cannot save build\n");
    return false;
}

static bool source_file(const char *path) {
    struct stat st;
    return !stat(path, &st) && S_ISREG(st.st_mode);
}

static bool build(const char *id, enum build_mode mode, const char *input, struct build_log *log) {
    struct app_launcher launcher = {0};
    if (!read_project(id, &launcher, log)) return false;
    char main_c[64], main_ra2[64], assets_dir[64];
    snprintf(main_c, sizeof(main_c), "/apps/%s/src/main.c", id);
    snprintf(main_ra2, sizeof(main_ra2), "/apps/%s/src/main.ra2", id);
    snprintf(assets_dir, sizeof(assets_dir), "/apps/%s/src/assets", id);
    bool c = source_file(main_c), rabbit2 = source_file(main_ra2);
    if (c == rabbit2) {
        build_print(log, c ? "Keep only one of main.c and main.ra2 in the source directory\n"
                     : "Create main.c or main.ra2 in the source directory first\n");
        return false;
    }
    size_t size, length;
    void *payload;
    if (rabbit2) {
        char error[512] = {0};
        payload = rabbit2_build(main_ra2, assets_dir, &size, error, sizeof(error));
        if (!payload) {
            build_print(log, "Rabbit2 build failed: ");
            build_print(log, *error ? error : "unknown error");
            build_print(log, "\n");
        }
    } else payload = compile(main_c, &size, log);
    if (!payload) return false;
    const char *base = rabbit2 ? "/lib/tcc/rabbit2.runtime" : "/lib/tcc/c.runtime";
    unsigned char *runtime = read_image(base, &length);
    if (!runtime) {
        build_print(log, "Cannot read app runtime\n");
        free(payload);
        return false;
    }
    size_t offset = (length + PAGE - 1) & ~(size_t)(PAGE - 1);
    size_t max_image = USER_IMAGE_END - USER_IMAGE_BASE;
    if (offset < length || size > max_image - offset ||
        sizeof(struct app_footer) > SIZE_MAX - (offset + size)) {
        build_print(log, "App image too large\n");
        free(runtime);
        free(payload);
        return false;
    }
    bool built = false;
    unsigned char *image = realloc(runtime, offset + size + sizeof(struct app_footer));
    if (!image) {
        build_print(log, "Out of memory\n");
        free(runtime);
    } else {
        memset(image + length, 0, offset - length);
        if (attach((Header *)image, offset, payload, size, rabbit2)) {
            memcpy(image + offset, payload, size);
            built = publish(id, &launcher, image, offset + size, mode, input, log);
            if (built && mode != TEST_ONLY) {
                build_print(log, "Built ");
                build_print(log, id);
                build_print(log, ". Open it from the dock\n");
            }
        } else build_print(log, "Cannot link app to SDK runtime\n");
        free(image);
    }
    free(payload);
    return built;
}

bool build_app(const char *id, enum build_mode mode, const char *input, struct build_log *log) {
    bool ok = build(id, mode, input, log);
    if (log) {
        free(log->lines);
        log->lines = NULL;
        log->line_count = log->line_capacity = 0;
    }
    return ok;
}
