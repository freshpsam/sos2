#ifndef SOS2_RUNTIME_FILES_H
#define SOS2_RUNTIME_FILES_H
#include <stdbool.h>
#include <stdint.h>

struct runtime_file {
    char name[128];
    uint32_t offset, size;
};

struct platform_devices;

bool runtime_files_init(struct platform_devices *);
uintptr_t runtime_files_base(void);
uint32_t runtime_files_size(void);
unsigned runtime_files_count(void);
const struct runtime_file *runtime_file_at(unsigned index);
const struct runtime_file *runtime_file_find(const char *path);
const void *runtime_file_data(const struct runtime_file *file);
#endif
