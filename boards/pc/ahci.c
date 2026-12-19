/* The OptiPlex 7050's Intel 200-series AHCI controller (8086:a282),
 * also q35's ICH9. AHCI 1.3.1 sections 3, 4 and 10: firmware has already
 * started the link. Take over each live ATA port, use slot 0 and a single
 * contiguous PRD, poll for completion. No NCQ, port multipliers or hotplug.
 * Only a partition boot takes the controller. Discovery reads whole-disk
 * sectors; the store sees LBAs relative to the verified partition only. */
#include "pc.h"
#include "pc_image.h"
#include "emmc_store.h"
#include "kernel_io.h"
#include "platform.h"
#include "wire.h"

enum {
    GHC = 0x04, PI = 0x0c, VS = 0x10, CAP2 = 0x24, BOHC = 0x28,
    CLB = 0, FB = 8, IS = 0x10, IE = 0x14, CMD = 0x18, TFD = 0x20, SIG = 0x24,
    SSTS = 0x28, SERR = 0x30, SACT = 0x34, CI = 0x38,
    ST = 1, FRE = 1 << 4, FR = 1 << 14, CR = 1 << 15,
    /* A link change invalidates the identification and all partition bounds. */
    FAULT = 0x7d000000 | (1 << 22) | (1 << 6),
    IDENTIFY = 0xec, READ_EXT = 0x25, WRITE_EXT = 0x35, FLUSH_EXT = 0xea,
    MAX_SECTORS = 256
};

_Static_assert(SYSTEM_BOOT_LIMIT == PC_SLOT_SECTORS * 512, "PC installation layout");
static const struct pci_function *controller;
static uintptr_t disk;
static bool attempted, failed;
/* The SOS2 partition, and the same disk's EFI system partition, written
 * only to replace SOS2's loader (esp_loader.c). */
static struct disk_partition volume, esp;

/* Static in the kernel's low identity map, including on 32-bit DMA HBAs.
 * Each running port owns its received FIS area even between commands. */
static uint32_t lists[32][256] __attribute__((aligned(1024)));
static uint8_t received[32][256] __attribute__((aligned(256)));
static struct {
    uint8_t fis[64], atapi[16], reserved[48];
    uint32_t address, high, pad, bytes;
} table __attribute__((aligned(128)));
static uint8_t buffer[MAX_SECTORS * 512] __attribute__((aligned(4096)));

void ahci_probe(struct platform_devices *d) {
    struct pci_function *f = pci_find(0x010601, 0xffffff, 0);
    if (f && f->bar_size[5] >= 0x180 && pci_map(d, f, 5)) controller = f;
}

static bool wait_clear(uintptr_t reg, uint32_t mask, unsigned us) {
    for (uint64_t end = time_us() + us; mmio_read32(reg) & mask;) {
        if (time_us() >= end) return false;
        kernel_io_wait();
    }
    return true;
}

static bool stop(uintptr_t port) {
    mmio_write32(port + CMD, mmio_read32(port + CMD) & ~ST);
    if (!wait_clear(port + CMD, CR, 500000)) return false;
    mmio_write32(port + CMD, mmio_read32(port + CMD) & ~FRE);
    return wait_clear(port + CMD, FR, 500000) && !mmio_read32(port + CI) &&
           !mmio_read32(port + SACT);
}

static bool start(uintptr_t port, unsigned i) {
    mmio_write32(port + IE, 0);
    if (!stop(port)) return false;
    mmio_write32(port + CLB, (uintptr_t)lists[i]);
    mmio_write32(port + CLB + 4, 0);
    mmio_write32(port + FB, (uintptr_t)received[i]);
    mmio_write32(port + FB + 4, 0);
    mmio_write32(port + SERR, UINT32_MAX);
    mmio_write32(port + IS, UINT32_MAX);
    mmio_write32(port + CMD, mmio_read32(port + CMD) | FRE);
    if (!wait_clear(port + TFD, 0x88, 2000000) || mmio_read32(port + SIG) != 0x101)
        return false;
    mmio_write32(port + CMD, mmio_read32(port + CMD) | ST);
    return true;
}

/* Never reuse a command table or bounce buffer after an error or timeout.
 * In particular, a late DMA cannot land in a caller's memory. */
static bool command(uintptr_t port, unsigned op, uint64_t lba, unsigned count) {
    uint32_t *slot = lists[(port - controller->mapped[5] - 0x100) / 0x80];
    if (failed || mmio_read32(port + CLB) != (uintptr_t)slot || count > MAX_SECTORS ||
        (mmio_read32(port + SSTS) & 15) != 3 ||
        (mmio_read32(port + IS) & FAULT) || mmio_read32(port + CI) ||
        !wait_clear(port + TFD, 0x88, 500000))
        goto error;
    memset(&table, 0, sizeof(table));
    table.fis[0] = 0x27; /* register FIS, host to device */
    table.fis[1] = 0x80;
    table.fis[2] = (uint8_t)op;
    if (op == READ_EXT || op == WRITE_EXT) {
        table.fis[7] = 0x40;
        for (unsigned i = 0; i < 6; ++i) table.fis[4 + i + (i >= 3)] = (uint8_t)(lba >> (8 * i));
        put16(table.fis + 12, count);
    }
    if (count) {
        table.address = (uintptr_t)buffer;
        table.bytes = count * 512 - 1;
    }
    slot[0] = 5 | (op == WRITE_EXT ? 1 << 6 : 0) | (count ? 1 << 16 : 0);
    slot[1] = 0;
    slot[2] = (uintptr_t)&table;
    barrier();
    mmio_write32(port + CI, 1);
    uint64_t until = time_us() + (op == FLUSH_EXT ? 20000000 : 5000000);
    while (mmio_read32(port + CI) & 1) {
        if ((mmio_read32(port + IS) & FAULT) || time_us() >= until) goto error;
        kernel_io_wait();
    }
    barrier();
    if (!(mmio_read32(port + IS) & FAULT) && !(mmio_read32(port + TFD) & 0xa9) &&
        slot[1] == count * 512)
        return true;
error:
    pc_log("ahci: command %x failed, IS %x TFD %x", op, mmio_read32(port + IS),
           mmio_read32(port + TFD));
    failed = true;
    return false;
}

static bool discover_read(void *context, uint64_t sector, void *out) {
    if (!command((uintptr_t)context, READ_EXT, sector, 1)) return false;
    memcpy(out, buffer, 512);
    return true;
}

static bool serving(void) { return disk && !failed; }

static bool adopt(const struct platform_devices *d, uint64_t *sectors) {
    if (attempted) {
        *sectors = volume.sectors;
        return serving();
    }
    attempted = true;
    if (!controller || !d->has_boot_disk || !d->install_lba) return false;
    pci_enable(controller);
    uintptr_t hba = controller->mapped[5];
    if (mmio_read32(hba + VS) >= 0x10200 && (mmio_read32(hba + CAP2) & 1)) {
        mmio_write32(hba + BOHC, mmio_read32(hba + BOHC) | 2);
        if (!wait_clear(hba + BOHC, 0x11, 2500000)) return false;
    }
    mmio_write32(hba + GHC, 1u << 31); /* AHCI, no interrupts */
    uint32_t ports = mmio_read32(hba + PI);
    uintptr_t found = 0;
    for (unsigned i = 0; i < 32; ++i) {
        unsigned offset = 0x100 + 0x80 * i;
        if (!(ports & (1u << i)) || offset + 0x80 > controller->bar_size[5]) continue;
        uintptr_t port = hba + offset;
        if ((mmio_read32(port + SSTS) & 15) != 3 || !start(port, i)) continue;
        if (!command(port, IDENTIFY, 0, 1)) {
            if (!stop(port)) return false;
            failed = false;
            continue;
        }
        /* ATA IDENTIFY words 83, 100-103, 106 and 117-118: LBA48,
         * FLUSH CACHE EXT and 512-byte logical sectors. */
        uint16_t features = le16(buffer + 166), geometry = le16(buffer + 212);
        uint64_t size = le64(buffer + 200);
        if ((features & 0xe400) != 0x6400 || size < PC_INSTALL_MIN || size > UINT32_MAX ||
            ((geometry & 0xd000) == 0x5000 && le32(buffer + 234) != 256))
            continue;
        if (!command(port, READ_EXT, 1, 1)) {
            if (!stop(port)) return false;
            failed = false;
            continue;
        }
        if (memcmp(buffer, "EFI PART", 8) || memcmp(buffer + 56, d->boot_disk_guid, 16)) continue;
        if (found || !disk_partition_install(discover_read, (void *)port, size, d->boot_disk_guid,
                                             d->install_lba, &volume))
            return false;
        found = port;
        pc_log("ahci: port %u, sos2 at %u, %u sectors", i, d->install_lba, (unsigned)volume.sectors);
        if (disk_partition_esp(discover_read, (void *)port, size, &esp))
            pc_log("ahci: EFI system partition at %u, %u sectors", (unsigned)esp.start,
                   (unsigned)esp.sectors);
    }
    if (!found || failed) return false;
    disk = found;
    *sectors = volume.sectors;
    return true;
}

/* count sectors from sector within a partition of the disk. */
static bool transfer(const struct disk_partition *p, bool writing, uint64_t sector, void *data,
                     unsigned count) {
    if (!serving() || !count || count > MAX_SECTORS || sector >= p->sectors ||
        count > p->sectors - sector)
        return false;
    if (writing) memcpy(buffer, data, count * 512);
    if (!command(disk, writing ? WRITE_EXT : READ_EXT, p->start + sector, count)) return false;
    if (!writing) memcpy(data, buffer, count * 512);
    return true;
}

static bool read_many(uint64_t sector, void *data, unsigned count) {
    return transfer(&volume, false, sector, data, count);
}

static bool write_many(uint64_t sector, const void *data, unsigned count) {
    return transfer(&volume, true, sector, (void *)data, count);
}

uint64_t ahci_esp_sectors(void) { return serving() ? esp.sectors : 0; }

bool ahci_esp_read(uint64_t sector, void *data, unsigned count) {
    return transfer(&esp, false, sector, data, count);
}

bool ahci_esp_write(uint64_t sector, const void *data, unsigned count) {
    return transfer(&esp, true, sector, (void *)data, count);
}

static bool read(uint64_t sector, void *data) { return read_many(sector, data, 1); }
static bool write(uint64_t sector, const void *data) { return write_many(sector, data, 1); }
static bool flush(void) { return serving() && command(disk, FLUSH_EXT, 0, 0); }

const struct emmc_card emmc_card = {.layout = EMMC_SYSTEM_PARTITION,
                                    .adopt = adopt,
                                    .serving = serving,
                                    .read = read,
                                    .write = write,
                                    .read_many = read_many,
                                    .write_many = write_many,
                                    .flush = flush};
