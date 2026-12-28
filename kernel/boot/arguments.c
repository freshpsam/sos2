#include "arguments.h"
#include "platform.h"

static const char blank[] = " \t";

bool boot_arguments_own(char *out, size_t size, const char *line) {
    size_t used = 0;
    out[0] = 0;
    for (size_t n; line += strspn(line, blank), (n = strcspn(line, blank)); line += n) {
        if (n < 5 || memcmp(line, "sos2.", 5)) continue;
        if (used + (used != 0) + n >= size) return false;
        if (used) out[used++] = ' ';
        memcpy(out + used, line, n);
        used += n;
        out[used] = 0;
    }
    return true;
}

unsigned boot_argument_count(const char *args, const char *key, const char **value,
                             size_t *length) {
    size_t skip = strlen(key);
    unsigned count = 0;
    for (size_t n; args += strspn(args, blank), (n = strcspn(args, blank)); args += n) {
        if (n < skip || memcmp(args, key, skip)) continue;
        *value = args + skip;
        *length = n - skip;
        ++count;
    }
    return count;
}

static _Noreturn void refuse(const char *problem, const char *key) {
    static char message[64]; /* the keys are short literals */
    stpcpy(stpcpy(message, problem), key);
    panic(message);
}

const char *boot_argument(const char *args, const char *key, size_t *length) {
    const char *value = 0;
    if (boot_argument_count(args, key, &value, length) > 1)
        refuse("boot argument given twice: ", key);
    return value;
}

bool boot_argument_copy(const char *args, const char *key, char *out, size_t size) {
    size_t n;
    const char *value = boot_argument(args, key, &n);
    if (!value) return false;
    if (n >= size) refuse("boot argument too long: ", key);
    memcpy(out, value, n);
    out[n] = 0;
    return true;
}

bool boot_storage_installed(const char *args) {
    const char *value;
    size_t n;
    return boot_argument_count(args, "sos2.storage=", &value, &n) == 1 && n == 9 &&
           !memcmp(value, "installed", 9);
}
