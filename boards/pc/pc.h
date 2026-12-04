#ifndef SOS2_PC_H
#define SOS2_PC_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "fdt.h"
#include "graphics.h"
#include "user_input.h"
#include "usb_host.h"

/* A PC's drivers (boards/pc): PCI, and the devices beside it, which differ
 * by architecture (tools/build.mk). x64's kernel drives a real PC's
 * (pc_devices.c): USB on xHCI with its keyboards, mice and the stick SOS2
 * started from, Intel's network cards, HD Audio and the boot log. x86's
 * drives the v86 emulator's (v86_devices.c, docs/x86.md): the PS/2 keyboard
 * and mouse, an NE2000 and an IDE data disk. Everything is polled on CPU 0,
 * as the kernel's other drivers are. Drivers find their functions and ask
 * for their windows before the kernel maps its devices (board_handoff),
 * then start once it has (process_init's drivers, or
 * board_processes_ready). */

/* PCI (pci.c): configuration space through ECAM, or ports without it (v86);
 * memory BARs as the firmware assigned them. */
#define PCI_FUNCTIONS 256

struct pci_function {
    uint8_t bus, device, function;
    uint16_t vendor, id;
    uint32_t class; /* base class, sub-class and interface */
    uint64_t bar[6], bar_size[6];
    uintptr_t mapped[6]; /* where the kernel reaches each BAR pci_map mapped */
    int16_t bridge;      /* the bridge whose bus it is on (pci.c), or -1 */
};

void pci_scan(struct platform_devices *d);
/* The index-th function whose class matches under mask, or NULL. */
struct pci_function *pci_find(uint32_t class, uint32_t mask, unsigned index);
/* A memory BAR in the kernel's device mappings, reachable from now on at
 * f->mapped[bar]. */
bool pci_map(struct platform_devices *d, struct pci_function *f, unsigned bar);
/* An I/O BAR's first port, with I/O decoding on; false if bar is not one. */
bool pci_io(const struct pci_function *f, unsigned bar, uint16_t *base);
/* Memory decoding and bus mastering on, after the kernel's mappings: the
 * function's and every bridge's between it and the root, which forward its
 * DMA (firmware turns a bridge's on only for devices its own drivers use). */
void pci_enable(const struct pci_function *f);
/* A function's configuration space, a dword at a time. */
uint32_t pci_read32(const struct pci_function *f, unsigned offset);
void pci_write32(const struct pci_function *f, unsigned offset, uint32_t value);

/* The devices beside PCI, the architecture's (pc_devices.c on x64,
 * v86_devices.c on x86): found at the handoff, after pci_scan, when the
 * kernel maps their windows next; started once it has; and served on CPU
 * 0's loop (board_poll). The network card and sound, for kernel/net and
 * kernel/audio. The eMMC store's card (include/emmc_store.h) is the
 * architecture's too: the stick on x64 (usb_storage.c), the IDE disk on x86
 * (ata.c). */
struct net_device;
struct audio_device;
void pc_devices_handoff(struct platform_devices *d, const struct framebuffer *monitor);
void pc_devices_start(const struct platform_devices *d);
void pc_devices_poll(void);
bool pc_network_init(const struct platform_devices *d, struct net_device *device);
bool pc_audio_init(struct audio_device *device);

/* The power button (acpi_power.c): ACPI's fixed one. */
void acpi_power_start(const struct platform_devices *d);
bool acpi_power_pressed(void);

/* A real PC's (x64). */

/* USB on the xHCI controllers (xhci.c). */
void xhci_probe(struct platform_devices *d);
/* The controllers reset and their devices enumerated, once, after
 * vm_init; true while any runs. */
bool xhci_start(void);
/* Events: transfers completed (reports to their drivers) and ports
 * changed; in every wait. */
void xhci_poll(void);
/* xhci_poll, then devices gone released and new ones enumerated: on CPU
 * 0's loop (board_poll). */
void xhci_service(void);
/* Devices are numbered ("slot") across the controllers, which the class
 * drivers reach through xhci_usb_host (include/usb_host.h). */
extern const struct usb_host xhci_usb_host;
/* A control transfer on endpoint 0, waited for (up to timeout_us). */
bool usb_control(unsigned slot, uint8_t type, uint8_t request, uint16_t value, uint16_t index,
                 void *data, uint16_t length, uint32_t timeout_us);
/* A bulk transfer, waited for, yielding on the service worker; the bytes
 * moved in *done. */
bool usb_bulk(const struct usb_endpoint *e, void *data, uint32_t length, uint32_t *done,
              uint32_t timeout_us);
/* An endpoint's halt cleared on the device (CLEAR_FEATURE ENDPOINT_HALT)
 * and on the controller: the data toggle starts afresh on both, and the
 * ring again past what was queued. */
bool usb_clear_halt(const struct usb_endpoint *e);
/* The stick's class driver, which xhci.c calls for each mass storage
 * interface it configures, and as its device goes. */
bool usb_storage_attach(unsigned slot, unsigned interface, const struct usb_endpoint *in,
                        const struct usb_endpoint *out);
void usb_storage_detach(unsigned slot);
/* The network card: an Intel I225 or I226, or the 82576 QEMU emulates as
 * "igb" (igc.c), else an Intel 82574L (e1000e.c), QEMU's PC card. */
void igc_probe(struct platform_devices *d);
bool igc_init(const struct platform_devices *d, struct net_device *device);
void e1000e_probe(struct platform_devices *d);
bool e1000e_init(const struct platform_devices *d, struct net_device *device);
/* Sound (hda.c): Intel High Definition Audio, the first controller whose
 * first codec has an analog output. */
void hda_probe(struct platform_devices *d);
bool hda_init(struct audio_device *device);
/* The boot log (pc_log.c): a line of printf-style text (%s %c %d %u %x,
 * 0-padding, widths, l and ll), kept, then written to SOS2/LOG.TXT in an
 * installed stick's EFI partition by the service worker: from the first
 * pc_log_flush, then every few seconds while lines arrive (pc_log_poll).
 * Its access to the stick (usb_storage.c) fails only itself, never the
 * stick's storage, and needs the stick the store adopted. */
void pc_log(const char *format, ...) __attribute__((format(printf, 1, 2)));
void pc_log_flush(const struct platform_devices *d);
void pc_log_poll(const struct platform_devices *d);
bool usb_storage_log_stick(uint64_t *sectors);
bool usb_storage_log_read(uint64_t sector, void *data);
bool usb_storage_log_write(uint64_t sector, const void *data, unsigned count);
bool usb_storage_log_flush(void);

/* v86's (x86). */

/* The 8042's PS/2 keyboard and mouse (ps2.c): set up once, then read on CPU
 * 0's loop into kernel/usb/hid.c's queues. */
void ps2_start(void);
void ps2_poll(void);
/* The network card: an NE2000 (ne2k.c), v86's. */
bool ne2k_init(const struct platform_devices *d, struct net_device *device);
#endif
