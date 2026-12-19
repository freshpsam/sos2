#ifndef SOS2_PC_H
#define SOS2_PC_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "fdt.h"
#include "kernel_graphics.h"
#include "user_abi.h"
#include "usb_host.h"

/* A PC's drivers (boards/pc): PCI, and the devices beside it, which differ
 * by architecture (tools/build.mk). x64's kernel drives a real PC's
 * (pc_devices.c): USB on xHCI with keyboards, mice, Wi-Fi and mass storage,
 * SATA on AHCI, Intel's network cards, HD Audio and the USB boot log. x86's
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
/* A window no BAR describes, such as a hidden function's, in the kernel's
 * device mappings: where the kernel reaches it from now on, or 0. */
uintptr_t pci_map_window(struct platform_devices *d, uint64_t start, uint64_t size);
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
 * architecture's too: USB or SATA on x64, the IDE disk on x86
 * (ata.c). */
struct net_device;
struct audio_device;
void pc_devices_handoff(struct platform_devices *d, const struct framebuffer *monitor);
void pc_devices_start(const struct platform_devices *d);
void pc_devices_poll(void);
bool pc_network_init(const struct platform_devices *d, struct net_device *device);

/* The power button (acpi_power.c): ACPI's fixed one. */
void acpi_power_start(const struct platform_devices *d);
bool acpi_power_pressed(void);

/* A real PC's (x64). */

/* Only for a system loaded from a shared disk's SOS2 partition. */
void ahci_probe(struct platform_devices *d);
/* The installed disk's EFI system partition, on the I/O worker: its
 * sectors (0 without one), and up to 256 of them at a time. emmc_card's
 * flush covers it. */
uint64_t ahci_esp_sectors(void);
bool ahci_esp_read(uint64_t sector, void *data, unsigned count);
bool ahci_esp_write(uint64_t sector, const void *data, unsigned count);

/* USB on the xHCI controllers (xhci.c). */
void xhci_probe(struct platform_devices *d);
/* The controllers reset and their devices enumerated, once, after
 * vm_init; true while any runs. */
bool xhci_start(void);
/* Process events and re-enumerate changed ports on CPU 0. */
void xhci_service(void);
/* A control transfer on endpoint 0, waited for (up to timeout_us). */
bool usb_control(unsigned slot, uint8_t type, uint8_t request, uint16_t value, uint16_t index,
                 void *data, uint16_t length, uint32_t timeout_us);
/* A bulk transfer, waited for, yielding on the service worker; the bytes
 * moved in *done. */
bool usb_bulk(const struct usb_endpoint *e, void *data, uint32_t length, uint32_t *done,
              uint32_t timeout_us);
/* An idle radio can leave one bulk IN request outstanding indefinitely.
 * Completion is polled separately, -1 failed, 0 pending, 1 complete. */
bool usb_receive_start(const struct usb_endpoint *e, void *data, uint32_t length);
int usb_receive_poll(const struct usb_endpoint *e, uint32_t length, uint32_t *done);
void usb_receive_stop(const struct usb_endpoint *e);
/* The OptiPlex's high-speed USB Wi-Fi adapter, Realtek 0bda:a811. */
bool rtl8821au_interface(unsigned slot, const uint8_t *config, unsigned length,
                         struct usb_interface *out);
bool rtl8821au_attach(const struct usb_interface *interface);
void rtl8821au_detach(unsigned slot);
bool rtl8821au_network(struct net_device *device);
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
/* Graphics (gpu_intel.c): Intel Gen9 integrated GPUs (Skylake through Comet
 * Lake) over RCS0 Execlists for WebGL and OpenGL ES. */
void intel_gpu_probe(struct platform_devices *d);
void intel_gpu_start(void);
/* Timestamped boot diagnostics (pc_log.c), in memory and, on an installed
 * system, in the staging slot's log areas (include/boot/pc_image.h): this
 * boot's and the one before. Persist on the I/O worker, or where no disk
 * command can be under way: a restart from it, or a panic off its stack. */
void pc_log(const char *format, ...) __attribute__((format(printf, 1, 2)));
bool pc_log_persist_pending(void);
void pc_log_persist(void);
/* Up to size bytes of this boot's log, or the boot before's, from offset:
 * the bytes copied, 0 at the end, or -1. */
int32_t pc_log_read(bool previous, uint32_t offset, void *out, uint32_t size);
/* The boot control block (boot_control.c) of the installed system; a
 * missing or damaged one reads as zeros. */
struct pc_boot_control;
bool pc_control_read(struct pc_boot_control *control);
bool pc_control_write(struct pc_boot_control *control);
/* After a panic (kernel_board.c's board_drivers): log it, save the log
 * where that is safe, and restart after 10 s. */
void pc_panic_recovery(const char *message, uint32_t affinity, uint32_t frequency);
/* The chipset's TCO watchdog (tco.c): found and started at the handoff,
 * which logs a restart it caused, then fed from CPU 0's loop: a PC whose
 * loop stops restarts about 2 minutes later. */
void tco_probe(struct platform_devices *d);
void tco_feed(void);
/* Replace EFI/SOS2/SOS2X64.EFI on the installed disk's ESP (esp_loader.c),
 * on the I/O worker: 0, or why not. */
const char *pc_loader_install(const void *file, uint32_t size);

/* v86's (x86). */

/* The 8042's PS/2 keyboard and mouse (ps2.c): set up once, then read on CPU
 * 0's loop into kernel/usb/hid.c's queues. */
void ps2_start(void);
void ps2_poll(void);
/* The network card: an NE2000 (ne2k.c), v86's. */
bool ne2k_init(const struct platform_devices *d, struct net_device *device);
#endif
