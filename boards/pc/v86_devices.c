#include "pc.h"

/* The v86 emulator's devices beside PCI, which x86's PC kernel drives
 * (tools/build.mk, docs/x86.md): the PS/2 keyboard and mouse (ps2.c), an
 * NE2000 (ne2k.c) and the IDE data disk (ata.c, the store's card). Its
 * sound is not SOS2's. */
void pc_devices_handoff(struct platform_devices *d, const struct framebuffer *monitor) {
    (void)d;
    (void)monitor;
}

void pc_devices_start(const struct platform_devices *d) {
    (void)d;
    ps2_start();
}

void pc_devices_poll(void) { ps2_poll(); }

bool pc_network_init(const struct platform_devices *d, struct net_device *device) {
    return ne2k_init(d, device);
}

bool board_audio_init(const struct platform_devices *d, struct audio_device *device) {
    (void)d;
    (void)device;
    return false;
}
