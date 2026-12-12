#include "pc.h"
#include "machine.h"
#include "page_alloc.h"
#include "platform.h"
#include "smp.h"

/* A real PC's devices beside PCI, which x64's PC kernel drives
 * (tools/build.mk): USB on xHCI, with its keyboards, mice and the stick
 * SOS2 started from (usb_storage.c, the store's card), Intel's network
 * cards and HD Audio, and the boot log on the stick (pc_log.c). */
static const struct platform_devices *logged; /* the boot log's, once USB runs */

/* The firmware's handoff, in the boot log. */
static void log_handoff(const struct platform_devices *d, const struct framebuffer *monitor) {
    pc_log("screen: %ux%u, %u bytes a row, framebuffer at %llx", monitor->width, monitor->height,
           monitor->stride, (unsigned long long)(uintptr_t)monitor->pixels);
    for (size_t i = 0; i < d->ram_region_count; ++i)
        pc_log("memory: RAM %llx-%llx", (unsigned long long)d->ram_regions[i].start,
               (unsigned long long)(d->ram_regions[i].start + d->ram_regions[i].size));
    pc_log("memory: %u reserved ranges; resources %llx-%llx", (unsigned)d->reserved_region_count,
           (unsigned long long)d->initrd_start, (unsigned long long)d->initrd_end);
    for (size_t i = 0; i < d->cpu_count; ++i) pc_log("cpu: APIC ID %u", (unsigned)d->cpu_mpidr[i]);
    pc_log("pci: configuration at %llx, buses %u-%u", (unsigned long long)d->ecam,
           (unsigned)d->ecam_first_bus, (unsigned)d->ecam_last_bus);
    const struct pci_function *f;
    for (unsigned i = 0; (f = pci_find(0, 0, i)); ++i) {
        unsigned bar = 0;
        while (bar < 6 && !f->bar_size[bar]) ++bar;
        if (bar == 6)
            pc_log("pci: %02x:%02x.%u %04x:%04x class %06x%s", f->bus, f->device, f->function,
                   f->vendor, f->id, f->class, f->bridge >= 0 ? ", behind a bridge" : "");
        else
            pc_log("pci: %02x:%02x.%u %04x:%04x class %06x, BAR%u %llx (%llu bytes)%s", f->bus,
                   f->device, f->function, f->vendor, f->id, f->class, bar,
                   (unsigned long long)f->bar[bar], (unsigned long long)f->bar_size[bar],
                   f->bridge >= 0 ? ", behind a bridge" : "");
    }
    /* The boot log is a file on the stick. Keep the remote desktop password
     * out of it while retaining the other arguments for diagnostics. */
    char arguments[sizeof(d->bootargs)];
    memcpy(arguments, d->bootargs, sizeof(arguments));
    const char key[] = "sos2.remote=";
    for (char *token = arguments; *token;) {
        token += strspn(token, " \t");
        size_t length = strcspn(token, " \t");
        if (length >= sizeof(key) - 1 && !memcmp(token, key, sizeof(key) - 1))
            memset(token + sizeof(key) - 1, '*', length - (sizeof(key) - 1));
        token += length;
    }
    pc_log("arguments: %s", arguments);
}

void pc_devices_handoff(struct platform_devices *d, const struct framebuffer *monitor) {
    log_handoff(d, monitor);
    xhci_probe(d);
    igc_probe(d);
    e1000e_probe(d);
    hda_probe(d);
}

void pc_devices_start(const struct platform_devices *d) {
    bool usb = xhci_start();
    pc_log("cpu: %u running (mask %x), %s, counter %u Hz; %u pages free",
           __builtin_popcount(smp_online()), smp_online(),
           machine_get()->timer.x2apic ? "x2APIC" : "xAPIC", arch_counter_frequency(),
           pages_available());
    pc_log("usb: %s", usb ? "running" : "no controller started");
    logged = d;
    pc_log_flush(d);
}

void pc_devices_poll(void) {
    xhci_service();
    if (logged) pc_log_poll(logged);
}

bool pc_network_init(const struct platform_devices *d, struct net_device *device) {
    if (igc_init(d, device) || e1000e_init(d, device)) return true;
    pc_log("network: no card SOS2 drives");
    return false;
}

bool board_audio_init(const struct platform_devices *d, struct audio_device *device) {
    (void)d;
    return hda_init(device);
}
