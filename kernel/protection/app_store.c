#include "app_store.h"
#include "platform.h"
#include "sha256.h"
#include <stddef.h>

/* A text field of length bytes: zero-terminated and zero-padded. */
static bool field(const char *text, size_t length) {
    const char *end = memchr(text, 0, length);
    if (!end) return false;
    for (const char *p = end; p < text + length; ++p)
        if (*p) return false;
    return true;
}

bool app_package_valid(const struct app_package *p, uint32_t size) {
    if (!field(p->id, sizeof(p->id)) || !app_id_valid(p->id) || !field(p->name, sizeof(p->name)))
        return false;
    size_t name = strlen(p->name);
    for (size_t i = 0; i < name; ++i)
        if (p->name[i] < ' ' || p->name[i] > '~') return false;
    return !memcmp(p->magic, "SOS2APP1", 8) && p->version == 1 && name && name <= APP_NAME_MAX &&
           p->icon_offset == APP_PACKAGE_HEADER && p->icon_size == APP_ICON_BYTES &&
           p->program_offset == APP_PROGRAM_OFFSET && p->program_size >= 52 &&
           p->program_size <= APP_PACKAGE_MAX - APP_PROGRAM_OFFSET &&
           p->size == APP_PROGRAM_OFFSET + p->program_size && p->size == size &&
           crc32_ieee(p, offsetof(struct app_package, crc32)) == p->crc32;
}
