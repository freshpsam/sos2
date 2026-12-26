#include "x86.h"
#include "boot/arguments.h"
#include "desktop/display.h"
#include "machine.h"
#include "platform.h"
#include "pc/boot_info.h"
#include "system/clock.h"
#include "wire.h"
#include <stddef.h>

/* x64's handoff and machine description for QEMU's microvm. Its PVH start
 * info stands in for a device tree: the memory map, the initrd (QEMU's
 * -initrd, module 0) and the command line. microvm's virtio-mmio transports
 * are looked for at their fixed addresses on QEMU (ACPI's BOCHS tables).
 * ACPI gives the CPUs (MADT), the IOAPICs and the reset register (FADT).
 * Everything is read once, before the kernel's own tables, through boot.S's
 * identity map, and copied: nothing of the handoff stays in use. A PC is
 * handed SOS2's own boot information instead (boards/pc/boot_info.h):
 * the same memory map, resources and command line, ACPI's root pointer, and
 * from x64's UEFI loader the GOP framebuffer and the disk it came from. The
 * clock is the CMOS RTC, in UTC as QEMU keeps it. arch/x86 builds this file
 * too, as v86's PC only (docs/x86.md).
 * https://xenbits.xen.org/docs/unstable/misc/pvh.html
 * https://uefi.org/specs/ACPI/6.5/05_ACPI_Software_Programming_Model.html */
enum {
    START_INFO_MAGIC = 0x336ec578,
    LOW_MEMORY = 0x100000,
    /* QEMU microvm's virtio-mmio transports: 512 bytes each from here. */
    MICROVM_VIRTIO = 0xfeb00000,
    MICROVM_TRANSPORTS = 24,
    VIRTIO_MAGIC = 0x74726976 /* "virt" */
};

struct start_info {
    uint32_t magic, version, flags, nr_modules;
    uint64_t modlist, cmdline, rsdp, memmap;
    uint32_t memmap_entries, reserved;
};

struct module {
    uint64_t paddr, size, cmdline, reserved;
};

uintptr_t x86_ioapics[X86_IOAPICS];
unsigned x86_ioapic_count;
static struct machine machine;
static uintptr_t lapic = 0xfee00000;

/* The FADT's reset register, in memory or I/O space, and its value. */
static struct {
    uint64_t address;
    uint8_t value;
    bool present, io;
} reset;

static bool checksum(const unsigned char *p, size_t n) {
    unsigned char sum = 0;
    while (n--) sum += *p++;
    return !sum;
}

/* An address below 4 GiB, where boot.S's map reaches. */
static const unsigned char *low(uint64_t address, uint64_t size) {
    return address && size <= (1ull << 32) && address <= (1ull << 32) - size
               ? (const unsigned char *)(uintptr_t)address
               : 0;
}

/* An entire ACPI table must fit in boot.S's map before its checksum or any
 * variable-length record is read. */
static const unsigned char *table_at(uint64_t address, const char *signature) {
    const unsigned char *table = low(address, 36);
    if (!table || memcmp(table, signature, 4)) return 0;
    uint32_t size = le32(table + 4);
    return size >= 36 && low(address, size) && checksum(table, size) ? table : 0;
}

/* A table the RSDT or XSDT lists, by signature, checked. */
static const unsigned char *acpi_table(const unsigned char *root, bool extended,
                                       const char *signature) {
    uint32_t length = le32(root + 4);
    unsigned width = extended ? 8 : 4;
    for (uint32_t offset = 36; offset <= length - width; offset += width) {
        uint64_t address = extended ? le64(root + offset) : le32(root + offset);
        const unsigned char *table = table_at(address, signature);
        if (table) return table;
    }
    return 0;
}

static const unsigned char *find_rsdp(uint64_t hint) {
    const unsigned char *p = low(hint, 20);
    if (p && !memcmp(p, "RSD PTR ", 8) && checksum(p, 20)) return p;
    /* The BIOS area, on 16-byte boundaries. */
    for (uintptr_t at = 0xe0000; at < 0x100000; at += 16) {
        p = (const unsigned char *)at;
        if (!memcmp(p, "RSD PTR ", 8) && checksum(p, 20)) return p;
    }
    return 0;
}

/* Whether the ACPI tables are QEMU's own. */
static bool qemu;

/* An I/O port the FADT names in 32 bits, 0 for none. */
static uint16_t port(const unsigned char *p) { return le32(p) <= 0xffff ? (uint16_t)le32(p) : 0; }

static bool acpi(uint64_t hint, struct platform_devices *d) {
    const unsigned char *rsdp = find_rsdp(hint);
    if (!rsdp) return false;
    qemu = !memcmp(rsdp + 9, "BOCHS ", 6);
    const unsigned char *root = 0;
    if (rsdp[15] >= 2 && low((uintptr_t)rsdp, 36)) {
        uint32_t size = le32(rsdp + 20);
        if (size >= 36 && low((uintptr_t)rsdp, size) && checksum(rsdp, size))
            root = table_at(le64(rsdp + 24), "XSDT");
    }
    bool extended = root != 0;
    if (!root) root = table_at(le32(rsdp + 16), "RSDT");
    if (!root) return false;
    const unsigned char *madt = acpi_table(root, extended, "APIC");
    if (!madt || le32(madt + 4) < 44) return false;
    lapic = le32(madt + 36);
    uint32_t length = le32(madt + 4);
    for (uint32_t offset = 44; offset < length;) {
        if (length - offset < 2) return false;
        const unsigned char *e = madt + offset;
        unsigned type = e[0], size = e[1];
        if (size < 2 || size > length - offset) return false;
        uint32_t id = UINT32_MAX;
        /* Enabled processors only, not those a hotplug could add. */
        if (type == 0 && size >= 8 && (le32(e + 4) & 1)) id = e[3];
        else if (type == 9 && size >= 16 && (le32(e + 8) & 1)) id = le32(e + 4);
        else if (type == 1 && size >= 12 && x86_ioapic_count < X86_IOAPICS)
            x86_ioapics[x86_ioapic_count++] = le32(e + 4);
        else if (type == 5 && size >= 12 && le64(e + 4) < (1ull << 32))
            lapic = (uintptr_t)le64(e + 4);
        /* A processor some firmware lists twice (as xAPIC and x2APIC) once. */
        bool listed = false;
        for (unsigned i = 0; id != UINT32_MAX && i < d->cpu_count; ++i)
            listed |= d->cpu_mpidr[i] == id;
        if (id != UINT32_MAX && !listed && d->cpu_count < MAX_BOOT_CPUS)
            d->cpu_mpidr[d->cpu_count++] = id;
        offset += size;
    }
    /* PCI Express configuration space: segment 0's first window. */
    const unsigned char *mcfg = acpi_table(root, extended, "MCFG");
    for (uint32_t offset = 44; mcfg && offset <= le32(mcfg + 4) - 16; offset += 16) {
        const unsigned char *e = mcfg + offset;
        /* MCFG's base corresponds to bus zero, even when the first bus in
         * this window is higher (PCI Firmware Specification, 4.1.2). */
        uint64_t base = le64(e), span = ((uint64_t)e[11] + 1) << 20;
        if (!e[8] && !e[9] && e[10] <= e[11] && base && base <= UINT64_MAX - span) {
            d->ecam = base + ((uint64_t)e[10] << 20);
            d->ecam_first_bus = e[10];
            d->ecam_last_bus = e[11];
            break;
        }
    }
    const unsigned char *fadt = acpi_table(root, extended, "FACP");
    /* Fixed hardware in I/O space, unless the machine is hardware-reduced
     * (microvm) or its power button is AML's. */
    if (fadt && le32(fadt + 4) >= 116 && !(le32(fadt + 112) & (1u << 20))) {
        d->smi_command = port(fadt + 48);
        d->acpi_enable = fadt[52];
        d->pm1a_event = port(fadt + 56);
        d->pm1b_event = port(fadt + 60);
        d->pm1a_control = port(fadt + 64);
        d->pm1_event_length = fadt[88];
        d->fixed_power_button =
            !(le32(fadt + 112) & (1u << 4)) && d->pm1a_event && d->pm1_event_length >= 4;
    }
    if (fadt && le32(fadt + 4) >= 129 && (le32(fadt + 112) & (1u << 10)) && fadt[116] <= 1 &&
        le64(fadt + 120)) {
        reset.io = fadt[116] == 1;
        reset.address = le64(fadt + 120);
        reset.value = fadt[128];
        reset.present = reset.address < (reset.io ? 1ull << 16 : 1ull << 32);
    }
    return d->cpu_count != 0;
}

/* QEMU puts a PVH initrd flush against the top of RAM below 4 GiB, and
 * microvm's firmware (qboot) may reserve pages there for itself and load the
 * initrd over them afterwards (it does with a disk attached): the module list
 * says what they hold. The module's range becomes RAM, out of the firmware's
 * reservations, where the bundle is used in place. */
static bool claim_module(struct platform_devices *d, uint64_t start, uint64_t end) {
    if (start < LOW_MEMORY) return false;
    for (unsigned i = 0; i < d->ram_region_count; ++i) {
        struct memory_region *r = &d->ram_regions[i];
        uint64_t top = r->start + r->size;
        if (r->start > start || start > top || top >= end) continue;
        for (unsigned j = 0; j < d->ram_region_count; ++j)
            if (d->ram_regions[j].start >= top && d->ram_regions[j].start < end) return false;
        r->size = end - r->start;
    }
    for (unsigned i = 1; i < d->reserved_region_count;) {
        struct memory_region *r = &d->reserved_regions[i];
        uint64_t low = r->start, high = r->start + r->size;
        if (high <= start || end <= low) {
            ++i;
            continue;
        }
        if (low < start && end < high) {
            if (d->reserved_region_count == MAX_RESERVED_REGIONS) return false;
            d->reserved_regions[d->reserved_region_count++] =
                (struct memory_region){end, high - end};
        }
        if (low < start) *r = (struct memory_region){low, start - low}, ++i;
        else if (end < high) *r = (struct memory_region){end, high - end}, ++i;
        else *r = d->reserved_regions[--d->reserved_region_count];
    }
    return true;
}

/* Whether r holds part of [start, start + size). */
static bool holds(const struct memory_region *r, uint64_t start, uint64_t size) {
    return size && r->start < start + size && start < r->start + r->size;
}

/* The memory map, PVH's or the UEFI loader's (the same entries), with the
 * low megabyte (the BIOS's data, the SMP trampoline's page) kept out of the
 * pool. keep: the resources the loader placed, whose range stays. */
static bool memory_map(const struct sos2_memmap_entry *map, uint32_t count,
                       struct platform_devices *d, struct memory_region keep) {
    uint64_t kernel = (uintptr_t)__image_start;
    uint64_t kernel_size = (uintptr_t)(__image_end - __image_start);
    if (!count) return false;
    d->reserved_regions[d->reserved_region_count++] = (struct memory_region){0, LOW_MEMORY};
    for (uint32_t i = 0; i < count; ++i) {
        const struct sos2_memmap_entry *e = &map[i];
        if (!e->size || e->address > UINT64_MAX - e->size) return false;
        struct memory_region r = {e->address, e->size};
        if (e->type == SOS2_MEMMAP_RAM) {
            /* Past MAX_RAM_REGIONS, the largest (a PC's RAM above 4 GiB is
             * one range after many small ones below), but always the ranges
             * holding the kernel and the resources. */
            unsigned at = d->ram_region_count;
            if (at == MAX_RAM_REGIONS) {
                bool needed = holds(&r, kernel, kernel_size) || holds(&r, keep.start, keep.size);
                for (unsigned j = 0; j < MAX_RAM_REGIONS; ++j) {
                    const struct memory_region *q = &d->ram_regions[j];
                    if (holds(q, kernel, kernel_size) || holds(q, keep.start, keep.size)) continue;
                    if (at == MAX_RAM_REGIONS || q->size < d->ram_regions[at].size) at = j;
                }
                if (at == MAX_RAM_REGIONS || (!needed && d->ram_regions[at].size >= r.size))
                    continue;
            } else {
                ++d->ram_region_count;
            }
            d->ram_regions[at] = r;
        } else {
            if (d->reserved_region_count == MAX_RESERVED_REGIONS) return false;
            d->reserved_regions[d->reserved_region_count++] = r;
        }
    }
    return d->ram_region_count != 0;
}

static bool module(uint64_t start, uint64_t size, struct platform_devices *d) {
    if (!size || start > UINT64_MAX - size) return false;
    d->initrd = (struct memory_region){start, size};
    return claim_module(d, start, start + size);
}

/* A PC's screen as its loader set it up, XRGB8888 at base: its visible rows
 * only, mapped before vm_init where boot.S's map does not reach it (on x86,
 * through a window), and at once the panics' screen, so that a handoff
 * refused afterwards says why on it (a PC has no other way to tell) rather
 * than stopping on a black one. */
static bool loader_screen(struct platform_devices *d, uint64_t base, uint32_t width,
                          uint32_t height, uint32_t stride) {
    uint64_t bytes = (uint64_t)stride * height;
    if (!width || !height || stride / 4 < width || stride % 4 || !base || base & 3 ||
        base > (1ull << 46) - bytes)
        return false;
    bytes = (bytes + 4095) & ~4095ull;
    uintptr_t pixels = machine_early_map(base, bytes, true);
    if (!pixels) return false;
    d->framebuffer = (struct framebuffer){.pixels = (void *)pixels,
                                          .width = width,
                                          .height = height,
                                          .stride = stride,
                                          .format = PIXEL_XRGB8888};
    d->framebuffer_size = bytes;
    static struct framebuffer early_screen;
    early_screen = d->framebuffer;
    platform_set_framebuffer(&early_screen);
    return true;
}

#ifdef __i386__
/* v86's screen (docs/x86.md), which nothing sets up before the kernel: the
 * Bochs display's (v86's, QEMU's standard VGA) linear framebuffer mode,
 * SCREEN_HEIGHT rows, the desktop's own size, which it shows without
 * scaling, at 32 bits.
 * https://wiki.osdev.org/Bochs_VBE_Extensions */
enum {
    VBE_INDEX = 0x1ce,
    VBE_DATA = 0x1cf,
    VBE_ID = 0,
    VBE_XRES = 1,
    VBE_YRES = 2,
    VBE_BPP = 3,
    VBE_ENABLE = 4,
    VBE_VIRT_WIDTH = 6,
    VBE_X_OFFSET = 8,
    VBE_Y_OFFSET = 9,
    VBE_ENABLED = 0x01,
    VBE_LINEAR = 0x40,
    /* 16:9 at SCREEN_HEIGHT rows, a multiple of 8 as QEMU's VBE wants. */
    VBE_WIDTH = 848
};

static void vbe_write(uint16_t index, uint16_t value) {
    x86_outw(VBE_INDEX, index);
    x86_outw(VBE_DATA, value);
}

static uint16_t vbe_read(uint16_t index) {
    x86_outw(VBE_INDEX, index);
    return x86_inw(VBE_DATA);
}

/* The Bochs display's framebuffer: memory BAR 0 of its PCI function
 * (1234:1111) on bus 0, read through configuration mechanism 1. */
static uint64_t vbe_framebuffer(void) {
    for (uint32_t device = 0; device < 32; ++device) {
        x86_outl(X86_PCI_ADDRESS, x86_pci_address(0, device, 0, 0));
        if (x86_inl(X86_PCI_DATA) != 0x11111234) continue;
        x86_outl(X86_PCI_ADDRESS, x86_pci_address(0, device, 0, 0x10));
        uint32_t bar = x86_inl(X86_PCI_DATA);
        return bar & 1 ? 0 : bar & ~0xfu;
    }
    return 0;
}

static bool vbe_screen(struct platform_devices *d) {
    uint16_t id = vbe_read(VBE_ID);
    uint64_t base = vbe_framebuffer();
    if (id < 0xb0c2 || id > 0xb0c5 || !base) return false;
    vbe_write(VBE_ENABLE, 0);
    vbe_write(VBE_XRES, VBE_WIDTH);
    vbe_write(VBE_YRES, SCREEN_HEIGHT);
    vbe_write(VBE_BPP, 32);
    vbe_write(VBE_VIRT_WIDTH, VBE_WIDTH);
    vbe_write(VBE_X_OFFSET, 0);
    vbe_write(VBE_Y_OFFSET, 0);
    vbe_write(VBE_ENABLE, VBE_ENABLED | VBE_LINEAR);
    uint32_t width = vbe_read(VBE_XRES), height = vbe_read(VBE_YRES);
    return width == VBE_WIDTH && height == SCREEN_HEIGHT && vbe_read(VBE_BPP) == 32 &&
           loader_screen(d, base, width, height, (uint32_t)vbe_read(VBE_VIRT_WIDTH) * 4);
}

/* Without ACPI, which its page turns on, v86 has no local APIC either. */
#define V86_ACPI " (in v86, enable ACPI)"
#else
#define V86_ACPI ""
#endif

_Static_assert(sizeof(struct sos2_boot_info) == SOS2_BOOT_INFO_SIZE &&
                   offsetof(struct sos2_boot_info, module) == SOS2_BOOT_INFO_MODULE &&
                   offsetof(struct sos2_boot_info, command_line) == SOS2_BOOT_INFO_COMMAND_LINE &&
                   offsetof(struct sos2_boot_info, memmap_entries) ==
                       SOS2_BOOT_INFO_MEMMAP_ENTRIES &&
                   offsetof(struct sos2_boot_info, memmap) == SOS2_BOOT_INFO_MEMMAP &&
                   sizeof(struct sos2_memmap_entry) == SOS2_MEMMAP_ENTRY_SIZE,
               "boards/pc/boot_info.h's offsets for linux_boot.S");

/* A PC's boot information: no virtio devices. On x64 the GOP framebuffer,
 * wherever the graphics card's window lies (a PC's is often far above
 * 4 GiB), whose size GOP may give as the card's whole aperture; on x86
 * v86's Bochs display, whose mode the kernel sets. */
static bool pc_boot(const struct sos2_boot_info *b, struct platform_devices *d) {
    if (b->version != SOS2_BOOT_INFO_VERSION || b->size != sizeof(*b)) return false;
#ifdef __i386__
    if (!vbe_screen(d)) return false;
#else
    if (b->format != SOS2_PIXEL_XRGB8888 || (uint64_t)b->stride * b->height > b->framebuffer_size ||
        !loader_screen(d, b->framebuffer, b->width, b->height, b->stride))
        return false;
#endif
    if (b->memmap_entries > SOS2_BOOT_MEMMAP_MAX ||
        !memory_map(b->memmap, b->memmap_entries, d,
                    (struct memory_region){b->module, b->module_size}))
        panic("the firmware's memory map: unusable");
    if (!module(b->module, b->module_size, d)) panic("the system's resources: outside RAM");
    if (!memchr(b->command_line, 0, sizeof(b->command_line)))
        panic("the system's command line: invalid");
    if (!boot_arguments_own(d->bootargs, sizeof(d->bootargs), b->command_line))
        panic("sos2.* boot arguments: too long");
    if (!acpi(b->rsdp, d))
        panic("ACPI: no valid root table or MADT, or no enabled processor in it" V86_ACPI);
    for (size_t i = 0; i < sizeof(b->disk_guid); ++i) d->has_boot_disk |= b->disk_guid[i] != 0;
    memcpy(d->boot_disk_guid, b->disk_guid, sizeof(d->boot_disk_guid));
    d->install_lba = b->install_lba;
    return true;
}

bool machine_discover(const void *handoff, struct platform_devices *d) {
    *d = (struct platform_devices){0};
    const struct sos2_boot_info *b = handoff;
    if (low((uintptr_t)b, sizeof(*b)) && b->magic == SOS2_BOOT_INFO_MAGIC) return pc_boot(b, d);
    const struct start_info *s = handoff;
    if (!low((uintptr_t)s, sizeof(*s)) || s->magic != START_INFO_MAGIC || s->version < 1)
        return false;
    const struct sos2_memmap_entry *map =
        (const void *)low(s->memmap, (uint64_t)s->memmap_entries * sizeof(*map));
    static const struct module none;
    const struct module *m = s->nr_modules ? (const void *)low(s->modlist, sizeof(*m)) : &none;
    if (!map || !m ||
        !memory_map(map, s->memmap_entries, d, (struct memory_region){m->paddr, m->size}) ||
        (s->nr_modules && !module(m->paddr, m->size, d)))
        return false;
    const char *cmdline = (const char *)low(s->cmdline, 1);
    if (cmdline && !boot_arguments_own(d->bootargs, sizeof(d->bootargs), cmdline))
        panic("sos2.* boot arguments: too long");
    if (!acpi(s->rsdp, d)) return false;
    /* Empty transports still answer with the magic (device ID 0); the
     * drivers look for theirs. */
    if (qemu)
        for (unsigned i = 0; i < MICROVM_TRANSPORTS && d->virtio_count < MAX_VIRTIO; ++i) {
            uintptr_t base = MICROVM_VIRTIO + 512 * i;
            if (mmio_read32(base) == VIRTIO_MAGIC) d->virtio[d->virtio_count++] = base;
        }
    return true;
}

/* The MMIO the kernel maps (arch/x64/mmu.c), in whole pages, at the
 * addresses the kernel reaches it by: the local APIC (xAPIC's registers),
 * the IOAPICs, the virtio transports, an MMIO reset register, a PC's
 * framebuffer, write-combining, and its drivers' PCI windows. */
static bool mapping(uint64_t start, uint64_t size, bool write_combining) {
    uint64_t first = start & ~(uint64_t)4095, end = (start + size + 4095) & ~(uint64_t)4095;
    if (!size || start > UINT64_MAX - size - 4095 || end - first > UINT32_MAX ||
        machine.device_count == sizeof(machine.devices) / sizeof(machine.devices[0]))
        return false;
    machine.devices[machine.device_count++] =
        (struct machine_mapping){(uintptr_t)first, (uint32_t)(end - first), write_combining};
    return true;
}

/* A device's registers mapped: the address the kernel reaches them by
 * (machine_early_map), 0 if none. */
static uintptr_t device(uint64_t start, uint32_t size) {
    uintptr_t at = machine_early_map(start, size, false);
    return at && mapping(at, size, false) ? at : 0;
}

bool machine_init(const struct platform_devices *d) {
    if (!x86_features.x2apic && !(lapic = device(lapic, 0x1000))) return false;
    machine.timer = (struct timer_route){.x2apic = x86_features.x2apic,
                                         .lapic = x86_features.x2apic ? 0 : lapic};
    for (unsigned i = 0; i < x86_ioapic_count; ++i)
        if (!(x86_ioapics[i] = device(x86_ioapics[i], 0x20))) return false;
    /* The virtio drivers reach the transports by their own addresses. */
    for (size_t i = 0; i < d->virtio_count; ++i)
        if (device(d->virtio[i], 0x200) != d->virtio[i]) return false;
    if (reset.present && !reset.io && !(reset.address = device(reset.address, 1))) return false;
    if (d->framebuffer_size &&
        !mapping((uintptr_t)d->framebuffer.pixels, d->framebuffer_size, true))
        return false;
    for (size_t i = 0; i < d->mmio_count; ++i)
        if (!mapping(d->mmio[i].start, d->mmio[i].size, false)) return false;
    return true;
}

const struct machine *machine_get(void) { return &machine; }

/* The CMOS clock: wait out an update, read until two reads agree, then
 * decode BCD and the 12-hour form where register B says so. */
static uint8_t cmos(uint8_t index) {
    x86_outb(0x70, index);
    return x86_inb(0x71);
}

enum rtc_kind rtc_kind(void) { return RTC_UNIX; }

bool rtc_read(uint32_t *seconds) {
    if (!seconds) return false;
    uint8_t now[7], again[7];
    for (unsigned attempt = 0;; ++attempt) {
        if (attempt == 8) return false;
        for (unsigned spins = 0; cmos(0x0a) & 0x80; ++spins)
            if (spins > 1000000) return false;
        static const uint8_t index[7] = {0x00, 0x02, 0x04, 0x07, 0x08, 0x09, 0x32};
        for (unsigned i = 0; i < 7; ++i) now[i] = cmos(index[i]);
        for (unsigned spins = 0; cmos(0x0a) & 0x80; ++spins)
            if (spins > 1000000) return false;
        for (unsigned i = 0; i < 7; ++i) again[i] = cmos(index[i]);
        if (!memcmp(now, again, sizeof(now))) break;
    }
    uint8_t b = cmos(0x0b);
    bool pm = !(b & 2) && (now[2] & 0x80);
    now[2] &= 0x7f;
    if (!(b & 4))
        for (unsigned i = 0; i < 7; ++i) now[i] = (uint8_t)((now[i] >> 4) * 10 + (now[i] & 15));
    unsigned hour = now[2] % 12 + (pm ? 12 : 0), year = now[6] * 100u + now[5];
    if (b & 2) hour = now[2];
    if (now[6] < 19 || now[6] > 99) year = 2000 + now[5];
    unsigned month = now[4], day = now[3];
    return day <= 31 && unix_time(year, month, day, hour, now[1], now[0], seconds);
}

_Noreturn const char *machine_restart(void) {
    if (reset.present) {
        if (reset.io) x86_outb((uint16_t)reset.address, reset.value);
        else mmio_write8((uintptr_t)reset.address, reset.value);
    }
    for (unsigned spins = 0; spins < 100000 && (x86_inb(0x64) & 2); ++spins) { }
    x86_outb(0x64, 0xfe); /* the keyboard controller's reset line */

    /* A triple fault: no IDT, then an exception. */
    struct __attribute__((packed)) {
        uint16_t limit;
        uint64_t base;
    } none = {0, 0};

    __asm__ volatile("lidt %0\n int3" : : "m"(none));
    for (;;) __asm__ volatile("cli\n hlt");
}
