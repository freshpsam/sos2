#include "emmc_store.h"
#include "disk_partition.h"
#include "kernel_io.h"
#include "platform.h"
#include "system_store.h"
#include "pc.h"

/* v86's hard disk as the eMMC store's card (include/emmc_store.h): an ATA
 * disk on the legacy IDE channels, polled PIO, LBA28 or LBA48, 512-byte
 * sectors, interrupts off (nIEN). Of the disks present it takes the one
 * whose GPT has the sos2-data partition (docs/x86.md). Two such disks
 * leave both unused. A command that fails, or a disk that stops answering,
 * stops it for the boot. Sectors move 32 bits at a time through the data
 * port, which v86 and QEMU take.
 * https://www.t13.org (ATA/ATAPI-6: 8.15 IDENTIFY DEVICE, 8.34 READ
 * SECTORS (EXT), 8.62 WRITE SECTORS (EXT), 8.13 FLUSH CACHE (EXT); 9.7 and
 * 9.8, the PIO protocols) */
enum {
    DATA = 0,
    ERROR = 1,
    COUNT = 2,
    LBA0 = 3,
    LBA1 = 4,
    LBA2 = 5,
    DEVICE = 6,
    STATUS = 7, /* COMMAND when written */
    ST_ERR = 0x01,
    ST_DRQ = 0x08,
    ST_DF = 0x20,
    ST_BSY = 0x80,
    ERR_ABRT = 0x04,
    CONTROL_NIEN = 0x02,
    DEVICE_LBA = 0xe0,
    IDENTIFY = 0xec,
    READ = 0x20,
    READ_EXT = 0x24,
    WRITE = 0x30,
    WRITE_EXT = 0x34,
    FLUSH = 0xe7,
    FLUSH_EXT = 0xea
};

#define TIMEOUT_US 5000000
#define FLUSH_US   30000000

struct drive {
    uint16_t io, control;
    uint8_t slave;
    bool lba48;
    uint64_t sectors;
};

/* The primary and secondary channels' ports. */
static const uint16_t channels[2][2] = {{0x1f0, 0x3f6}, {0x170, 0x376}};
/* disk: the one adopted, until a command fails. */
static struct drive found, *disk;
/* write_through: FLUSH CACHE aborted, so never sent again. */
static bool probed, write_through;

/* The 400 ns a status takes to follow a new selection: four reads of the
 * alternate status. */
static void settle(const struct drive *d) {
    for (unsigned i = 0; i < 4; ++i) (void)x86_inb(d->control);
}

/* The status once BSY clears, or 0xff after timeout_us. */
static uint8_t wait(const struct drive *d, uint64_t timeout_us) {
    uint8_t status = x86_inb(d->io + STATUS);
    for (uint64_t deadline = time_us() + timeout_us; status & ST_BSY;
         status = x86_inb(d->io + STATUS)) {
        if (time_us() > deadline) return 0xff;
        kernel_io_wait();
    }
    return status;
}

static bool select(const struct drive *d, uint8_t lba_high) {
    x86_outb(d->io + DEVICE, DEVICE_LBA | d->slave << 4 | lba_high);
    settle(d);
    uint8_t status = wait(d, TIMEOUT_US);
    return status != 0xff && !(status & ST_DRQ);
}

/* A command on count (0-256) sectors from sector. */
static bool command(const struct drive *d, uint8_t opcode, uint8_t opcode_ext, uint64_t sector,
                    unsigned count) {
    bool ext = d->lba48 && sector + count > 1u << 28;
    if (!select(d, ext ? 0 : (uint8_t)(sector >> 24 & 0x0f))) return false;
    if (ext) {
        x86_outb(d->io + COUNT, (uint8_t)(count >> 8));
        x86_outb(d->io + LBA0, (uint8_t)(sector >> 24));
        x86_outb(d->io + LBA1, (uint8_t)(sector >> 32));
        x86_outb(d->io + LBA2, (uint8_t)(sector >> 40));
    }
    x86_outb(d->io + COUNT, (uint8_t)count); /* 256 as 0 */
    x86_outb(d->io + LBA0, (uint8_t)sector);
    x86_outb(d->io + LBA1, (uint8_t)(sector >> 8));
    x86_outb(d->io + LBA2, (uint8_t)(sector >> 16));
    x86_outb(d->io + STATUS, ext ? opcode_ext : opcode);
    settle(d);
    return true;
}

/* A sector's data asked for or offered: DRQ, without an error. */
static bool data_ready(const struct drive *d) {
    uint8_t status = wait(d, TIMEOUT_US);
    return status != 0xff && (status & (ST_DRQ | ST_ERR | ST_DF)) == ST_DRQ;
}

static bool done(const struct drive *d) {
    uint8_t status = wait(d, TIMEOUT_US);
    return status != 0xff && !(status & (ST_ERR | ST_DF | ST_DRQ));
}

/* count (1-256) sectors from sector into in, or from out, by PIO. */
static bool transfer(const struct drive *d, uint64_t sector, unsigned count, void *in,
                     const void *out) {
    if (!count || count > 256 || sector >= d->sectors || count > d->sectors - sector ||
        !(in ? command(d, READ, READ_EXT, sector, count)
             : command(d, WRITE, WRITE_EXT, sector, count)))
        return false;
    for (unsigned i = 0; i < count; ++i) {
        if (!data_ready(d)) return false;
        if (in) x86_insl(d->io + DATA, (unsigned char *)in + (size_t)i * 512, 128);
        else {
            x86_outsl(d->io + DATA, (const unsigned char *)out + (size_t)i * 512, 128);
            settle(d);
        }
    }
    return done(d);
}

/* The disk's size and LBA48 from IDENTIFY DEVICE; false for no device (a
 * floating bus reads 0 or 0xff), a packet device (a CD drive, which aborts
 * the command) or one without LBA. */
static bool identify(struct drive *d) {
    static uint16_t words[256];
    x86_outb(d->control, CONTROL_NIEN);
    x86_outb(d->io + DEVICE, DEVICE_LBA | d->slave << 4);
    settle(d);
    uint8_t status = x86_inb(d->io + STATUS);
    if (!status || status == 0xff || !command(d, IDENTIFY, IDENTIFY, 0, 0)) return false;
    settle(d);
    if (!x86_inb(d->io + STATUS) || !data_ready(d)) return false;
    x86_insl(d->io + DATA, words, 128);
    if (!done(d) || words[0] & 0x8000 || !(words[49] & 0x200)) return false;
    d->lba48 = (words[83] & 0xc400) == 0x4400;
    uint64_t lba48_sectors = (uint64_t)words[103] << 48 | (uint64_t)words[102] << 32 |
                             (uint64_t)words[101] << 16 | words[100];
    if (d->lba48 && lba48_sectors > (1ull << 48)) return false;
    d->sectors = d->lba48 ? lba48_sectors : (uint32_t)words[61] << 16 | words[60];
    return d->sectors != 0;
}

static bool read_sector(void *context, uint64_t sector, void *data) {
    return transfer(context, sector, 1, data, 0);
}

/* The one disk with an sos2-data partition, looked for once a boot. */
static bool adopt(const struct platform_devices *d, uint64_t *sectors) {
    (void)d;
    if (!probed) {
        probed = true;
        unsigned count = 0;
        for (unsigned i = 0; i < 4; ++i) {
            struct drive drive = {channels[i / 2][0], channels[i / 2][1], (uint8_t)(i % 2), false,
                                  0};
            struct disk_partition data;
            if (identify(&drive) && disk_partition_find(read_sector, &drive, drive.sectors, &data)) {
                found = drive;
                ++count;
            }
        }
        if (count == 1) disk = &found;
    }
    if (!disk) return false;
    *sectors = disk->sectors;
    return true;
}

static bool serving(void) { return disk != 0; }

static bool stop(void) {
    disk = 0;
    return false;
}

static bool read_many(uint64_t sector, void *data, unsigned count) {
    return (disk && transfer(disk, sector, count, data, 0)) || stop();
}

static bool read(uint64_t sector, void *data) { return read_many(sector, data, 1); }

static bool write_many(uint64_t sector, const void *data, unsigned count) {
    return (disk && transfer(disk, sector, count, 0, data)) || stop();
}

static bool write(uint64_t sector, const void *data) { return write_many(sector, data, 1); }

/* FLUSH CACHE; a disk that aborts it writes through, and is not asked again. */
static bool flush(void) {
    if (!disk || !select(disk, 0)) return stop();
    if (write_through) return true;
    x86_outb(disk->io + STATUS, disk->lba48 ? FLUSH_EXT : FLUSH);
    settle(disk);
    uint8_t status = wait(disk, FLUSH_US);
    if (status == 0xff) return stop();
    if (!(status & (ST_ERR | ST_DF))) return true;
    if (!(status & ST_DF) && x86_inb(disk->io + ERROR) & ERR_ABRT) {
        write_through = true;
        return true;
    }
    return stop();
}

const struct emmc_card emmc_card = {.layout = EMMC_DATA_DISK,
                                    .adopt = adopt,
                                    .serving = serving,
                                    .read = read,
                                    .write = write,
                                    .read_many = read_many,
                                    .write_many = write_many,
                                    .flush = flush};
