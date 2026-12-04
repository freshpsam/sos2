#include "pc.h"
#include "disk_partition.h"
#include "kernel_io.h"
#include "platform.h"
#include <stdarg.h>

/* A PC's boot log: what the kernel found in the firmware's handoff and did
 * with each device, as lines stamped with seconds since the start, kept in
 * RAM and written over SOS2/LOG.TXT in the stick's EFI partition, which
 * another computer mounts and reads. tools/package_pc.py makes the file,
 * its clusters contiguous and first in the partition, and names its
 * sectors on an installed system's command line (sos2.log=FIRST,COUNT);
 * the stick must be the one the store adopted, the file's first line the
 * log's own and the FAT must agree before anything is written there. The
 * service worker writes it, at most every LOG_PERIOD_US while lines
 * arrive, through access of its own that never stops the stick's storage
 * (usb_storage.c); the first write of each start also blanks what an
 * earlier, longer log left. */
#define LOG_BYTES     (128 * 1024)
#define LOG_PERIOD_US 2000000
#define LINE          240

static const char header[] = "SOS2 boot log\n";
static char text[LOG_BYTES];
static size_t used, written;
static uint64_t first_sector, written_at;
static unsigned sectors;
static enum { UNKNOWN, ON, OFF } target;
static bool blanked, full;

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

static uint16_t le16(const unsigned char *p) { return (uint16_t)(p[0] | p[1] << 8); }

static uint32_t le32(const unsigned char *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static unsigned char sector[512] __attribute__((aligned(8)));

static bool read_sector(void *context, uint64_t at, void *data) {
    (void)context;
    return usb_storage_log_read(at, data);
}

/* The EFI partition's FAT32, as far as LOG.TXT needs it. */
static struct {
    uint64_t fat, data;
    uint32_t per_cluster, last_cluster;
} esp;

static uint64_t cluster_sector(uint32_t cluster) {
    return esp.data + (uint64_t)(cluster - 2) * esp.per_cluster;
}

static bool fat_entry(uint32_t cluster, uint32_t *next) {
    if (cluster < 2 || cluster > esp.last_cluster) return false;
    if (!usb_storage_log_read(esp.fat + cluster / 128, sector)) return false;
    *next = le32(sector + cluster % 128 * 4) & 0x0fffffff;
    return true;
}

/* The entry named name (8.3, space-padded), a directory or a file as asked,
 * in the directory starting at cluster: its first cluster and size. */
static bool find(uint32_t cluster, const char name[11], bool directory, uint32_t *first,
                 uint32_t *size) {
    for (unsigned clusters = 0; clusters < 64 && cluster >= 2 && cluster <= esp.last_cluster; ++clusters) {
        for (unsigned s = 0; s < esp.per_cluster; ++s) {
            if (!usb_storage_log_read(cluster_sector(cluster) + s, sector)) return false;
            for (unsigned e = 0; e < 512; e += 32) {
                const unsigned char *entry = sector + e;
                if (!entry[0]) return false; /* the directory's end */
                if (entry[0] == 0xe5 || (entry[11] & 0x0f) == 0x0f || memcmp(entry, name, 11) ||
                    !(entry[11] & 0x10) != !directory)
                    continue;
                *first = (uint32_t)le16(entry + 20) << 16 | le16(entry + 26);
                *size = le32(entry + 28);
                return true;
            }
        }
        if (!fat_entry(cluster, &cluster)) return false;
    }
    return false;
}

/* LOG.TXT as the EFI partition's FAT records it: SOS2/LOG.TXT starting at
 * the first sector, at least count sectors long, its clusters in one run,
 * so that the log never writes over another file another computer put
 * where the log's clusters were. */
static bool fat_confirms(uint64_t first, unsigned count, uint64_t stick) {
    struct disk_partition part;
    if (!disk_partition_named(read_sector, 0, stick, "EFI system partition", &part) ||
        !usb_storage_log_read(part.start, sector) || sector[510] != 0x55 || sector[511] != 0xaa ||
        le16(sector + 11) != 512 || !sector[13] || !le16(sector + 14) || !sector[16] ||
        le16(sector + 22) || !le32(sector + 36))
        return false;
    esp.per_cluster = sector[13];
    uint32_t total = le32(sector + 32), fat_sectors = le32(sector + 36);
    /* With mirroring disabled the other FATs can be out of date. */
    uint16_t flags = le16(sector + 40);
    unsigned active = flags & 0x80 ? flags & 0x0f : 0;
    uint64_t first_data = le16(sector + 14) + (uint64_t)sector[16] * fat_sectors;
    if ((esp.per_cluster & (esp.per_cluster - 1)) || active >= sector[16] ||
        total > part.sectors || first_data >= total)
        return false;
    uint64_t clusters = (total - first_data) / esp.per_cluster;
    if (!clusters || clusters + 1 >= 0x0ffffff0 || clusters + 2 > (uint64_t)fat_sectors * 128)
        return false;
    esp.last_cluster = (uint32_t)clusters + 1;
    esp.fat = part.start + le16(sector + 14) + (uint64_t)active * fat_sectors;
    esp.data = part.start + first_data;
    uint32_t root = le32(sector + 44), folder, ignored, cluster, size;
    if (!find(root, "SOS2       ", true, &folder, &ignored) ||
        !find(folder, "LOG     TXT", false, &cluster, &size) || cluster < 2 || cluster > esp.last_cluster ||
        cluster_sector(cluster) != first || size < (uint64_t)count * 512)
        return false;
    unsigned needed = (count + esp.per_cluster - 1) / esp.per_cluster;
    if (needed - 1 > esp.last_cluster - cluster) return false;
    for (unsigned i = 0; i < needed; ++i) {
        uint32_t next;
        if (!fat_entry(cluster + i, &next)) return false;
        if (i + 1 < needed) {
            if (next != cluster + i + 1) return false;
        } else if (next < 0x0ffffff8 && (next < 2 || next > esp.last_cluster)) return false;
    }
    return true;
}

/* sos2.log=FIRST,COUNT among the arguments; the stick the store adopted
 * (none in a RAM session, which leaves the stick untouched); the file's
 * first line the log's own, and the FAT agreeing. */
static bool target_ready(const struct platform_devices *d) {
    if (target != UNKNOWN) return target == ON;
    target = OFF;
    size_t n;
    const char *at = boot_argument(d->bootargs, "sos2.log=", &n);
    if (!at) return false;
    const char *end = at + n;
    uint64_t first = 0, count = 0, stick;
    while (at < end && *at >= '0' && *at <= '9') first = first * 10 + (uint64_t)(*at++ - '0');
    if (at == end || *at++ != ',') return false;
    while (at < end && *at >= '0' && *at <= '9') count = count * 10 + (uint64_t)(*at++ - '0');
    if (!first || count < LOG_BYTES / 512 || count > 4096 || at != end ||
        !usb_storage_log_stick(&stick) || first > stick || count > stick - first ||
        !usb_storage_log_read(first, sector) || memcmp(sector, header, sizeof(header) - 1) ||
        !fat_confirms(first, (unsigned)count, stick)) {
        pc_log("log: not written to the stick (no installed stick, or LOG.TXT is not as packaged)");
        return false;
    }
    first_sector = first;
    sectors = (unsigned)count;
    target = ON;
    return true;
}

static bool write_sectors(size_t from, size_t to) {
    static unsigned char block[8 * 512] __attribute__((aligned(8)));
    for (size_t at = from; at < to; at += sizeof(block)) {
        size_t n = to - at < sizeof(block) ? to - at : sizeof(block);
        size_t text_bytes = at < used ? (used - at < n ? used - at : n) : 0;
        if (text_bytes) memcpy(block, text + at, text_bytes);
        memset(block + text_bytes, ' ', sizeof(block) - text_bytes);
        if (!usb_storage_log_write(first_sector + at / 512, block, (unsigned)((n + 511) / 512)))
            return false;
    }
    return true;
}

/* On the service worker, whose waits leave CPU 0's loop running, as the
 * store's own transfers do. */
static void flush_job(void *argument) {
    if (!target_ready(argument)) return;
    size_t from = written / 512 * 512, to = (used + 511) / 512 * 512, upto = used;
    bool ok = write_sectors(from, to);
    if (ok && !blanked) ok = write_sectors(to, (size_t)sectors * 512);
    if (!ok || !usb_storage_log_flush()) {
        target = OFF;
        return;
    }
    written = upto;
    blanked = true;
    written_at = time_us();
}

void pc_log_flush(const struct platform_devices *d) {
    if (target == OFF || (written == used && blanked) || kernel_io_busy()) return;
    kernel_io_start(flush_job, (void *)d);
}

void pc_log_poll(const struct platform_devices *d) {
    if (time_us() - written_at >= LOG_PERIOD_US) pc_log_flush(d);
}
