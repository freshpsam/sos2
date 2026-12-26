#ifndef SOS2_APP_FILES_H
#define SOS2_APP_FILES_H
/* The files Shell writes for an installed app and the desktop reads. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define APP_ID_MAX    15u
#define APP_NAME_MAX  12u
#define APP_ICON_SIZE 48u

/* Stored at the end of bin/program so an ordinary file copy retains
 * everything needed to check the executable. */
struct app_footer {
    uint32_t abi;
    uint8_t sha256[32];
};

/* bin/launcher starts with "program\n" and the display name followed by LF.
 * The rest is a character and LF, or 48 x 48 little-endian ARGB8888 pixels. */
struct app_launcher {
    char name[APP_NAME_MAX + 1];
    char icon; /* zero selects pixels */
    uint32_t pixels[APP_ICON_SIZE * APP_ICON_SIZE];
};

/* An app id, which names its project directory: 1..APP_ID_MAX lowercase letters,
 * digits and hyphens. */
static inline bool app_id_valid(const char *id) {
    size_t n = 0;
    for (; id[n]; ++n) {
        char c = id[n];
        if (n == APP_ID_MAX || !((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'))
            return false;
    }
    return n > 0;
}
#endif
