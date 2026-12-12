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
#include "rabbit.h"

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

static unsigned char *compile(const char *source, size_t *size) {
    char path[] = "/tmp/.link-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) {
        term_print("Cannot create temporary file\n");
        return NULL;
    }
    close(fd);
    unsigned char *image = NULL;
    if (!link_c(source, path)) {
        image = read_image(path, size);
        if (!image) term_print("Cannot read linked program\n");
    }
    unlink(path);
    return image;
}

static Segment *segments(Header *h, size_t size, unsigned extra) {
    if (size < sizeof(*h) || h->type != 2 || h->machine != USER_ABI_MACHINE ||
        h->phentsize != sizeof(Segment) || h->phnum + extra > 8 ||
        h->phoff != sizeof(*h) || size - sizeof(*h) < (h->phnum + extra) * sizeof(Segment))
        return NULL;
    return (Segment *)(h + 1);
}

/* The SDK runtime supplies the real process entry and TLS. Extend its ELF
 * program table in the first page. TinyCC can map part of the same file
 * page twice, once RX and once RW. Round each mapping down to a full page
 * as required by the kernel, without changing any relocated address. */
static bool attach(Header *runtime, size_t offset, void *payload, size_t size, bool rabbit) {
    Segment *out = segments(runtime, offset, 2);
    if (!out) return false;
    if (rabbit) {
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
        if (s.type != 1 || s.offset > size || s.filesz > size - s.offset ||
            s.vaddr < APP_PAYLOAD || (s.offset ^ s.vaddr) % PAGE) return false;
        unsigned pad = s.offset % PAGE;
        s.vaddr -= pad;
        s.paddr = s.vaddr;
        s.offset += offset - pad;
        s.filesz += pad;
        s.memsz += pad;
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
                    unsigned char *image, size_t size) {
    struct app_footer footer = {.abi = USER_ABI_VERSION};
    if (mbedtls_sha256(image, size, footer.sha256, 0)) return false;
    memcpy(image + size, &footer, sizeof(footer));
    char program[64], launcher[64], text[48];
    char executable[USER_PATH_MAX + 1], metadata[USER_PATH_MAX + 1];
    snprintf(program, sizeof(program), "/apps/%s/bin", id);
    if (mkdir(program, 0755) && errno != EEXIST) return false;
    snprintf(program, sizeof(program), "/apps/%s/bin/program", id);
    snprintf(launcher, sizeof(launcher), "/apps/%s/bin/launcher", id);
    snprintf(text, sizeof(text), "program\n%s\n%c\n", label->name, label->icon);
    if (!stage_file(program, executable, image, size + sizeof(footer))) return false;
    if (stage_file(launcher, metadata, text, strlen(text))) {
        if (install_pair(program, executable, launcher, metadata)) return true;
        unlink(metadata);
    }
    unlink(executable);
    return false;
}

static bool source_file(const char *path) {
    struct stat st;
    return !stat(path, &st) && S_ISREG(st.st_mode);
}

void build_app(const char *id) {
    struct app_launcher launcher = {0};
    if (!read_project(id, &launcher)) return;
    char main_c[64], main_ra[64];
    snprintf(main_c, sizeof(main_c), "/apps/%s/src/main.c", id);
    snprintf(main_ra, sizeof(main_ra), "/apps/%s/src/main.ra", id);
    bool c = source_file(main_c), rabbit = source_file(main_ra);
    if (c == rabbit) {
        term_print(c ? "Keep only one of src/main.c and src/main.ra\n"
                     : "Create src/main.c or src/main.ra first\n");
        return;
    }
    size_t size, length;
    void *payload = rabbit ? rabbit_build(main_ra, &size) : compile(main_c, &size);
    if (!payload) return;
    const char *base = rabbit ? "/lib/tcc/rabbit.runtime" : "/lib/tcc/c.runtime";
    unsigned char *runtime = read_image(base, &length);
    if (!runtime) {
        term_print("Cannot read app runtime\n");
        free(payload);
        return;
    }
    size_t offset = (length + PAGE - 1) & ~(size_t)(PAGE - 1);
    unsigned char *image = realloc(runtime, offset + size + sizeof(struct app_footer));
    if (!image) {
        term_print("Out of memory\n");
        free(runtime);
    } else {
        memset(image + length, 0, offset - length);
        if (attach((Header *)image, offset, payload, size, rabbit)) {
            memcpy(image + offset, payload, size);
            if (publish(id, &launcher, image, offset + size)) {
                term_print("Built ");
                term_print(id);
                term_print(". Open it from the dock\n");
            } else term_print("Cannot save build\n");
        } else term_print("Cannot link app to SDK runtime\n");
        free(image);
    }
    free(payload);
}
