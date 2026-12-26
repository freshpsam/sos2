#include "runtime_files.h"
#include "platform.h"
#include "memory.h"
#include "bundle.h"

struct bundle {
    uint32_t magic, version, size, count;
    struct runtime_file files[];
};
static const struct bundle *bundle;

bool runtime_files_init(struct platform_devices *d) {
    if (!boot_memory_available(d, d->initrd.start, d->initrd.size)) return false;
    const struct bundle *b = (const struct bundle *)(uintptr_t)d->initrd.start;
    /* A SORZ ramdisk expands into free RAM first; a SORB one is used in place. */
    if (d->initrd.size >= BOOT_BUNDLE_HEADER && b->magic == BOOT_BUNDLE_MAGIC) {
        if (!boot_bundle_prepare(d)) return false;
        b = (const struct bundle *)(uintptr_t)d->initrd.start;
    }
    if (d->initrd.size < 16 || d->initrd.size > 256u * 1024 * 1024 ||
        b->magic != 0x42524f53 /* "SORB" */ || b->version != 1 || b->count > 128 ||
        b->size < 16 + b->count * sizeof(struct runtime_file) || b->size > d->initrd.size)
        return false;
    for (uint32_t i = 0; i < b->count; ++i) {
        const struct runtime_file *f = &b->files[i];
        if (f->name[0] != '/' || !memchr(f->name, 0, sizeof(f->name)) ||
            f->offset < 16 + b->count * sizeof(*f) || f->offset > b->size ||
            f->size > b->size - f->offset)
            return false;
        for (uint32_t j = 0; j < i; ++j)
            if (!strcmp(f->name, b->files[j].name)) return false;
    }
    bundle = b;
    return true;
}

uintptr_t runtime_files_base(void) { return (uintptr_t)bundle; }

uint32_t runtime_files_size(void) { return bundle ? bundle->size : 0; }

unsigned runtime_files_count(void) { return bundle ? bundle->count : 0; }

const struct runtime_file *runtime_file_at(unsigned index) {
    return bundle && index < bundle->count ? &bundle->files[index] : 0;
}

const struct runtime_file *runtime_file_find(const char *path) {
    if (bundle)
        for (uint32_t i = 0; i < bundle->count; ++i)
            if (!strcmp(path, bundle->files[i].name)) return &bundle->files[i];
    return 0;
}

const void *runtime_file_data(const struct runtime_file *file) {
    return (const unsigned char *)bundle + file->offset;
}
