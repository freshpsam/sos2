#ifndef SOS2_APP_STORE_H
#define SOS2_APP_STORE_H
#include "apps.h"
#include "userdata.h"

/* A .sos2app package is a 512-byte header followed by its icon and static
 * ELF. Installed apps have versioned directories on userdata. */
enum {
    APP_PACKAGE_HEADER = 512,
    APP_ICON_BYTES = APP_ICON_SIZE * APP_ICON_SIZE * 4,
    APP_PROGRAM_OFFSET = APP_PACKAGE_HEADER + APP_ICON_BYTES,
    APP_PACKAGE_MAX = USERDATA_FILE_MAX
};

struct app_package {
    char magic[8];         /* "SOS2APP1" */
    uint32_t version, abi; /* 1, the USER_ABI_VERSION it was built for */
    char id[16], name[16]; /* zero-padded */
    uint32_t icon_offset, icon_size, program_offset, program_size, size;
    uint8_t sha256[32]; /* of the bytes after this header */
    uint32_t crc32;     /* of the 100 bytes above */
};

_Static_assert(sizeof(struct app_package) == 104, "app package header layout");

/* The launcher file is the package up to the first byte of the ELF. */
struct app_launcher {
    struct app_package package;
    uint8_t reserved[APP_PACKAGE_HEADER - sizeof(struct app_package)];
    uint32_t icon[APP_ICON_SIZE * APP_ICON_SIZE];
};

_Static_assert(sizeof(struct app_launcher) == APP_PROGRAM_OFFSET, "app launcher layout");

/* A package's header and size checked: magic, version, id, name, the icon
 * and program where they belong, its CRC-32. The ABI and SHA-256 are the
 * caller's to check. */
bool app_package_valid(const struct app_package *, uint32_t size);
/* At boot: the apps installed in the store, into the registry (apps.c). */
void app_store_load(void);
int32_t app_store_remove(const char *id, const char **message);
#endif
