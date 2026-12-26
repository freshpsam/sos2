#include "pc.h"
#include "platform.h"
#include "machine.h"

/* PCI on a PC: configuration space through ECAM (ACPI's MCFG, read by
 * arch/x64/machine.c), or without one (a BIOS-era PC's, v86's) through
 * configuration mechanism 1's two ports; the functions on the first bus and
 * behind its bridges, and their memory BARs as the firmware assigned them,
 * sized with decoding off. The buses found are mapped as one window, with
 * the BARs the drivers ask for. No interrupts: the drivers poll.
 * https://pcisig.com (PCI Local Bus 3.0, 6.1 and 6.2.5; PCIe 7.2.2) */
static struct pci_function functions[PCI_FUNCTIONS];
static unsigned function_count;
/* The bridges found, each with its own bridge in .bridge. */
static struct pci_function bridges[PCI_FUNCTIONS];
static unsigned bridge_count;
static uintptr_t ecam; /* where the kernel reaches the first bus's, or 0 for ports */
static uint8_t first_bus, last_bus;
static bool bus_seen[256];

static uintptr_t config(const struct pci_function *f, unsigned offset) {
    return ecam + ((uintptr_t)(f->bus - first_bus) << 20 | (uintptr_t)f->device << 15 |
                   (uintptr_t)f->function << 12 | offset);
}

/* Mechanism 1: the dword's address, then the data port of the byte wanted. */
static uint16_t port(const struct pci_function *f, unsigned offset) {
    x86_outl(X86_PCI_ADDRESS, x86_pci_address(f->bus, f->device, f->function, offset));
    return (uint16_t)(X86_PCI_DATA + (offset & 3));
}

uint32_t pci_read32(const struct pci_function *f, unsigned offset) {
    return ecam ? mmio_read32(config(f, offset)) : x86_inl(port(f, offset));
}

void pci_write32(const struct pci_function *f, unsigned offset, uint32_t value) {
    if (ecam) mmio_write32(config(f, offset), value);
    else x86_outl(port(f, offset), value);
}

static uint16_t read16(const struct pci_function *f, unsigned offset) {
    return ecam ? mmio_read16(config(f, offset)) : x86_inw(port(f, offset));
}

static void write16(const struct pci_function *f, unsigned offset, uint16_t value) {
    if (ecam) mmio_write16(config(f, offset), value);
    else x86_outw(port(f, offset), value);
}

static uint8_t read8(const struct pci_function *f, unsigned offset) {
    return ecam ? mmio_read8(config(f, offset)) : x86_inb(port(f, offset));
}

/* The memory BARs: each written with ones, decoding off, for its size. */
static void read_bars(struct pci_function *f) {
    uint16_t command = read16(f, 4);
    write16(f, 4, command & ~3u);
    for (unsigned i = 0; i < 6; ++i) {
        unsigned offset = 0x10 + 4 * i;
        uint32_t low = pci_read32(f, offset);
        if (low & 1) continue; /* I/O space */
        bool wide = ((low >> 1) & 3) == 2 && i < 5;
        pci_write32(f, offset, 0xffffffff);
        uint64_t mask = pci_read32(f, offset) & ~0xfu;
        pci_write32(f, offset, low);
        uint64_t address = low & ~0xfu;
        if (wide) {
            uint32_t high = pci_read32(f, offset + 4);
            pci_write32(f, offset + 4, 0xffffffff);
            mask |= (uint64_t)pci_read32(f, offset + 4) << 32;
            pci_write32(f, offset + 4, high);
            address |= (uint64_t)high << 32;
        }
        bool sized = (mask & ~0xfull) != 0;
        if (!wide) mask |= 0xffffffff00000000ull;
        if (sized && address) {
            f->bar[i] = address;
            f->bar_size[i] = ~mask + 1;
        }
        if (wide) ++i;
    }
    write16(f, 4, command);
}

static void scan_bus(unsigned bus, unsigned depth, int bridge) {
    if (bus < first_bus || bus > last_bus || bus_seen[bus] || depth > 8) return;
    bus_seen[bus] = true;
    for (unsigned device = 0; device < 32; ++device)
        for (unsigned function = 0; function < 8; ++function) {
            struct pci_function probe = {.bus = (uint8_t)bus,
                                         .device = (uint8_t)device,
                                         .function = (uint8_t)function,
                                         .bridge = (int16_t)bridge};
            uint32_t id = pci_read32(&probe, 0);
            if ((id & 0xffff) == 0xffff) {
                if (!function) break;
                continue;
            }
            uint8_t header = read8(&probe, 0xe);
            if ((header & 0x7f) == 1) {
                /* Past the table, its bus is still scanned, its devices'
                 * DMA then forwarded only as far as the firmware set. */
                int below = bridge;
                if (bridge_count < sizeof(bridges) / sizeof(bridges[0])) {
                    bridges[bridge_count] = probe;
                    below = (int)bridge_count++;
                }
                scan_bus(read8(&probe, 0x19), depth + 1, below);
            } else if (!(header & 0x7f) && function_count < PCI_FUNCTIONS) {
                struct pci_function *f = &functions[function_count++];
                *f = probe;
                f->vendor = (uint16_t)id;
                f->id = (uint16_t)(id >> 16);
                f->class = pci_read32(f, 8) >> 8;
                read_bars(f);
            }
            if (!function && !(header & 0x80)) break;
        }
}

static bool map(struct platform_devices *d, uint64_t start, uint64_t size) {
    if (d->mmio_count == sizeof(d->mmio) / sizeof(d->mmio[0])) return false;
    d->mmio[d->mmio_count++] = (struct memory_region){start, size};
    return true;
}

/* Before the kernel maps the buses found: ECAM's whole range reachable at
 * once (machine_early_map). */
void pci_scan(struct platform_devices *d) {
    function_count = bridge_count = 0;
    ecam = 0;
    first_bus = 0;
    last_bus = 255;
    if (d->ecam && d->ecam_last_bus >= d->ecam_first_bus) {
        uint64_t bytes = (uint64_t)(d->ecam_last_bus - d->ecam_first_bus + 1) << 20;
        if ((ecam = machine_early_map(d->ecam, bytes, false))) {
            first_bus = d->ecam_first_bus;
            last_bus = d->ecam_last_bus;
        }
    }
    scan_bus(first_bus, 0, -1);
    /* The buses found, as one window: one of the kernel's device mappings
     * however many buses there are. */
    if (!ecam) return;
    unsigned low = 256, high = 0;
    for (unsigned bus = first_bus; bus <= last_bus; ++bus)
        if (bus_seen[bus]) {
            if (bus < low) low = bus;
            high = bus;
        }
    if (low <= high && !map(d, ecam + ((uintptr_t)(low - first_bus) << 20),
                            (uint64_t)(high - low + 1) << 20))
        ecam = 0;
}

struct pci_function *pci_find(uint32_t class, uint32_t mask, unsigned index) {
    for (unsigned i = 0; i < function_count; ++i)
        if ((functions[i].class & mask) == (class & mask) && !index--) return &functions[i];
    return 0;
}

uintptr_t pci_map_window(struct platform_devices *d, uint64_t start, uint64_t size) {
    uintptr_t at = machine_early_map(start, size, false);
    return at && map(d, at, size) ? at : 0;
}

bool pci_map(struct platform_devices *d, struct pci_function *f, unsigned bar) {
    if (bar >= 6 || !f->bar_size[bar]) return false;
    return (f->mapped[bar] = pci_map_window(d, f->bar[bar], f->bar_size[bar])) != 0;
}

bool pci_io(const struct pci_function *f, unsigned bar, uint16_t *base) {
    uint32_t value = bar < 6 ? pci_read32(f, 0x10 + 4 * bar) : 0;
    if (!(value & 1) || !(value & ~3u) || value > 0xffff) return false;
    *base = (uint16_t)(value & ~3u);
    write16(f, 4, read16(f, 4) | 0x1); /* I/O decoding */
    return true;
}

void pci_enable(const struct pci_function *f) {
    for (int b = f->bridge; b >= 0 && b < (int)bridge_count; b = bridges[b].bridge)
        write16(&bridges[b], 4, read16(&bridges[b], 4) | 0x6);
    write16(f, 4, read16(f, 4) | 0x6);
}
