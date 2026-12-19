#include "pc.h"
#include "kernel_io.h"
#include "machine.h"
#include "pc_image.h"
#include "platform.h"
#include "system_store.h"
#include <stdarg.h>

/* Timestamped boot diagnostics for the debugger, in memory and, on an
 * installed system, in one of the staging slot's two log areas: a sector
 * with LOG_MAGIC and the text's length, then the text. Each boot takes the
 * area the last did not (the boot control block names it), so the boot
 * before stays readable, a failed trial's included. */
#define LOG_BYTES (128 * 1024)
#define LINE      240
#define LOG_MAGIC "SOS2LOG1"
#define FLUSH_US  2000000
_Static_assert(512 + LOG_BYTES <= PC_LOG_BYTES, "a log fits its area");

static const char header[] = "SOS2 boot log\n";
static char text[LOG_BYTES];
static size_t used;
static bool full;
static struct {
    bool chosen, failed;
    unsigned area;
    size_t saved;
    uint64_t at;
} persisted;
static uint32_t piece[1024];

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
                int64_t signed_value = longs >= 2 ? va_arg(args, long long)
                                     : longs == 1 ? va_arg(args, long)
                                                  : va_arg(args, int);
                if (signed_value < 0) p = put(p, end, '-');
                value = signed_value < 0 ? 0ull - (uint64_t)signed_value : (uint64_t)signed_value;
            } else {
                value = longs >= 2 ? va_arg(args, unsigned long long)
                      : longs == 1 ? va_arg(args, unsigned long)
                                   : va_arg(args, unsigned);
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

/* The log areas. */

static uint64_t area_sector(unsigned area) { return (PC_LOG_OFFSET + area * PC_LOG_BYTES) / 512; }

bool pc_log_persist_pending(void) {
    if (persisted.failed || !system_store_sectors(SYSTEM_CACHE)) return false;
    return !persisted.chosen || (used > persisted.saved && time_us() - persisted.at >= FLUSH_US);
}

/* The text from the sector holding the last saved byte, then the length. */
void pc_log_persist(void) {
    if (persisted.failed || !system_store_sectors(SYSTEM_CACHE)) return;
    if (!persisted.chosen) {
        struct pc_boot_control control;
        pc_control_read(&control);
        unsigned area = control.log = !control.log;
        /* The area's old header goes first: no length may cover new text. */
        memset(piece, 0, 512);
        if (!pc_control_write(&control) ||
            !system_store_write(SYSTEM_CACHE, area_sector(area), piece, 1))
            goto failed;
        persisted.chosen = true;
        persisted.area = area;
    }
    size_t end = used;
    uint64_t base = area_sector(persisted.area);
    for (size_t at = persisted.saved / 512 * 512; at < end; at += sizeof(piece)) {
        size_t n = end - at < sizeof(piece) ? end - at : sizeof(piece);
        memset(piece, 0, sizeof(piece));
        memcpy(piece, text + at, n);
        if (!system_store_write(SYSTEM_CACHE, base + 1 + at / 512, piece,
                                (unsigned)((n + 511) / 512)))
            goto failed;
    }
    memset(piece, 0, 512);
    memcpy(piece, LOG_MAGIC, 8);
    piece[2] = (uint32_t)end;
    if (!system_store_write(SYSTEM_CACHE, base, piece, 1) || !system_store_sync()) goto failed;
    persisted.saved = end;
    persisted.at = time_us();
    return;
failed:
    persisted.failed = true;
}

int32_t pc_log_read(bool previous, uint32_t offset, void *out, uint32_t size) {
    if (!previous) {
        if (offset >= used) return 0;
        if (size > used - offset) size = (uint32_t)(used - offset);
        memcpy(out, text + offset, size);
        return (int32_t)size;
    }
    if (!persisted.chosen) pc_log_persist();
    if (!persisted.chosen) return -1;
    uint64_t base = area_sector(persisted.area ^ 1);
    if (!system_store_read(SYSTEM_CACHE, base, piece, 1) || memcmp(piece, LOG_MAGIC, 8) ||
        piece[2] > LOG_BYTES)
        return -1;
    uint32_t length = piece[2];
    if (offset >= length) return 0;
    if (size > length - offset) size = length - offset;
    if (size > sizeof(piece) - offset % 512) size = sizeof(piece) - offset % 512;
    unsigned sectors = (offset % 512 + size + 511) / 512;
    if (!system_store_read(SYSTEM_CACHE, base + 1 + offset / 512, piece, sectors)) return -1;
    memcpy(out, (const unsigned char *)piece + offset % 512, size);
    return (int32_t)size;
}

/* A panic restarts the PC, which may have no one at it. The log is saved
 * only off the I/O worker's stack, whose disk command could be half done;
 * the driver refuses a command while one is outstanding. */
void pc_panic_recovery(const char *message, uint32_t affinity, uint32_t frequency) {
    pc_log("panic on CPU %u: %s; restarting in 10 s", affinity, message);
    if (!affinity && !kernel_io_active()) pc_log_persist();
    if (frequency) delay_us(10000000);
    (void)machine_restart();
}
