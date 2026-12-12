#include "pc.h"
#include "platform.h"
#include <stdarg.h>

/* Timestamped boot diagnostics for the debugger. Keep them in memory
 * for the current boot only. The shared EFI partition belongs to firmware. */
#define LOG_BYTES (128 * 1024)
#define LINE      240

static const char header[] = "SOS2 boot log\n";
static char text[LOG_BYTES];
static size_t used;
static bool full;

static char *put(char *p, char *end, char c) {
    if (p < end) *p++ = c;
    return p;
}

static char *number(char *p, char *end, uint64_t value, unsigned base, unsigned width, char pad) {
    char digits[24];
    unsigned n = 0;
    do {
        digits[n++] = "0123456789abcdef"[value % base];
        value /= base;
    } while (value && n < sizeof(digits));
    for (; width > n; --width) p = put(p, end, pad);
    while (n) p = put(p, end, digits[--n]);
    return p;
}

/* %s %c %d %u %x with an optional 0 flag, width and l or ll. */
static char *format(char *p, char *end, const char *f, va_list args) {
    for (; *f; ++f) {
        if (*f != '%') {
            p = put(p, end, *f);
            continue;
        }
        char pad = ' ';
        unsigned width = 0, longs = 0;
        if (*++f == '0') pad = '0', ++f;
        while (*f >= '0' && *f <= '9') width = width * 10 + (unsigned)(*f++ - '0');
        while (*f == 'l') ++longs, ++f;
        if (!*f) break;
        if (*f == 's') {
            const char *s = va_arg(args, const char *);
            for (s = s ? s : "(null)"; *s; ++s) p = put(p, end, *s);
        } else if (*f == 'c') {
            p = put(p, end, (char)va_arg(args, int));
        } else if (*f == 'd' || *f == 'u' || *f == 'x') {
            uint64_t value;
            if (*f == 'd') {
                int64_t signed_value = longs ? va_arg(args, long long) : va_arg(args, int);
                if (signed_value < 0) p = put(p, end, '-');
                value = signed_value < 0 ? (uint64_t)-signed_value : (uint64_t)signed_value;
            } else {
                value = longs ? va_arg(args, unsigned long long) : va_arg(args, unsigned);
            }
            p = number(p, end, value, *f == 'x' ? 16 : 10, width, pad);
        } else {
            p = put(p, end, *f);
        }
    }
    return p;
}

void pc_log(const char *f, ...) {
    if (!used) {
        memcpy(text, header, sizeof(header) - 1);
        used = sizeof(header) - 1;
    }
    if (full) return;
    char line[LINE];
    char *p = line, *end = line + sizeof(line) - 1;
    uint64_t ms = time_us() / 1000;
    p = number(p, end, ms / 1000, 10, 5, ' ');
    p = put(p, end, '.');
    p = number(p, end, ms % 1000, 10, 3, '0');
    p = put(p, end, ' ');
    va_list args;
    va_start(args, f);
    p = format(p, end, f, args);
    va_end(args);
    *p++ = '\n';
    size_t n = (size_t)(p - line);
    static const char ended[] = "(the log is full)\n";
    if (used + n + sizeof(ended) > LOG_BYTES) {
        memcpy(text + used, ended, sizeof(ended) - 1);
        used += sizeof(ended) - 1;
        full = true;
        return;
    }
    memcpy(text + used, line, n);
    used += n;
}
