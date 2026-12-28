/* Writes an app's image for Shell's build: the compiled script and the files of
 * src/assets. bundle.c reads it. */
#include "internal.h"
#include "rabbit2.h"
#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static void put_u32(r2_buf *b, uint32_t v) {
    r2_buf_put(b, &v, sizeof(v));
}

static void put_str(r2_buf *b, const r2_str *s) {
    put_u32(b, s->len);
    r2_buf_put(b, s->data, s->len);
}

/* A function is in the constants of the one around it, and nowhere else. */
static void put_function(r2_buf *b, const r2_proto *p) {
    put_str(b, p->name);
    put_str(b, p->file);
    put_u32(b, p->arity);
    put_u32(b, p->upval_count);
    put_u32(b, p->code_len);
    put_u32(b, p->const_len);
    r2_buf_put(b, p->upvals, p->upval_count * sizeof(*p->upvals));
    r2_buf_put(b, p->code, p->code_len * sizeof(*p->code));
    for (uint32_t i = 0; i < p->const_len; i++) {
        r2_val v = p->consts[i];
        put_u32(b, v.type);
        if (v.type == R2_STR) put_str(b, (const r2_str *)v.obj);
        else if (v.type == R2_PROTO) put_function(b, (const r2_proto *)v.obj);
        else put_u32(b, (uint32_t)v.i);
    }
}

/* An image that grows, and what went wrong first. */
typedef struct {
    r2_buf out;
    char *error;
    size_t error_size;
    size_t root; /* length of the assets' folder and its slash */
} packer_t;

static bool pack_error(packer_t *p, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    if (!*p->error) vsnprintf(p->error, p->error_size, fmt, ap);
    va_end(ap);
    return false;
}

static bool put_folder(packer_t *p, const char *dir);

static bool put_asset(packer_t *p, const char *path) {
    const char *name = path + p->root;
    struct stat st;
    if (stat(path, &st) != 0) return pack_error(p, "cannot stat asset: %.80s", name);
    if (S_ISDIR(st.st_mode)) return put_folder(p, path);
    if (!S_ISREG(st.st_mode)) return true;
    if (st.st_size > (off_t)R2_ASSET_MAX) return pack_error(p, "asset too large: %.80s", name);
    size_t size;
    uint8_t *data = r2_read_file(path, R2_ASSET_MAX, &size);
    if (!data) return pack_error(p, "cannot read asset: %.80s", name);
    put_u32(&p->out, (uint32_t)strlen(name));
    put_u32(&p->out, (uint32_t)size);
    r2_buf_put(&p->out, name, strlen(name));
    r2_buf_put(&p->out, data, size);
    free(data);
    return true;
}

static bool put_folder(packer_t *p, const char *dir) {
    DIR *d = opendir(dir);
    if (!d && errno == ENOENT && strlen(dir) < p->root) return true; /* an app needs no assets */
    if (!d) return pack_error(p, "cannot open asset directory: %.80s", dir);
    bool ok = true;
    while (ok) {
        char path[USER_PATH_MAX + 1];
        errno = 0;
        struct dirent *entry = readdir(d);
        if (!entry && errno) ok = pack_error(p, "cannot list asset directory: %.80s", dir);
        if (!entry) break;
        if (entry->d_name[0] == '.') continue;
        int n = snprintf(path, sizeof(path), "%s/%s", dir, entry->d_name);
        ok = n < (int)sizeof(path) ? put_asset(p, path) : pack_error(p, "asset path too long");
    }
    closedir(d);
    return ok;
}

void *rabbit2_build(const char *main_path, const char *assets_dir, size_t *size, char *error,
                    size_t error_size) {
    packer_t p = {.error = error, .error_size = error_size, .root = strlen(assets_dir) + 1};
    char dir[USER_PATH_MAX + 1];
    const char *name = strrchr(main_path, '/') + 1;
    snprintf(dir, sizeof(dir), "%.*s", (int)(name - main_path - 1), main_path);
    *error = 0;
    size_t len;
    char *source = (char *)r2_read_file(main_path, R2_SOURCE_MAX, &len);
    if (!source) {
        pack_error(&p, "cannot read %s", main_path);
        return NULL;
    }
    r2_vm vm;
    r2_vm_init(&vm);
    vm.file_root = dir;
    r2_register_builtins(&vm);
    r2_closure *script = r2_compile_source(&vm, source, len, name, false);
    free(source);
    r2_bundle_header head = {.magic = R2_BUNDLE_MAGIC, .builtin_count = vm.builtin_count,
                             .global_count = vm.global_count};
    r2_buf_put(&p.out, &head, sizeof(head));
    if (script) {
        const r2_global *g = vm.globals + vm.builtin_count, *end = vm.globals + vm.global_count;
        while (g < end) put_str(&p.out, g++->name);
        put_function(&p.out, script->proto);
        head.code_size = (uint32_t)(p.out.len - sizeof(head));
        put_folder(&p, assets_dir);
        head.assets_size = (uint32_t)(p.out.len - sizeof(head) - head.code_size);
    } else {
        pack_error(&p, "%s", vm.error);
    }
    r2_vm_free(&vm);
    if (p.out.failed) pack_error(&p, "out of memory");
    if (p.out.len > 0x7FFFFFFFu) pack_error(&p, "bundle too large");
    if (*error) {
        free(p.out.data);
        return NULL;
    }
    memcpy(p.out.data, &head, sizeof(head));
    *size = p.out.len;
    return p.out.data;
}
