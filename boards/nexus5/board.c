#include "nexus5.h"
#include "boot/memory.h"
#include "memory/page_alloc.h"
#include "platform.h"

/* The stock bootloader's handoff: the kernel at 0x8000, the device tree
 * (boards/nexus5/boot.dts, completed with RAM, the command line and the
 * ramdisk) and the splash, which becomes the screen. */

static const struct platform_devices *handed;

const struct platform_devices *nexus5_devices(void) { return handed; }

const char *nexus5_handoff(struct platform_devices *d) {
    /* Only the validated splash can be the screen, including for errors. */
    d->framebuffer_size = 0;
    if (!d->board_tree) return "device tree is not the Nexus 5's";
    handed = d;
    uint32_t fb;
    const char *error = nexus5_display_handoff(&fb);
    if (error) return error;
    if (!fb || (fb & 4095)) return "splash not page-aligned";
    /* The portrait panel shows the desktop landscape (sdk/include/sos2/graphics.h). */
    d->framebuffer = (struct framebuffer){.pixels = (void *)(uintptr_t)fb,
                                          .width = NEXUS5_WIDTH,
                                          .height = NEXUS5_HEIGHT,
                                          .stride = NEXUS5_STRIDE,
                                          .format = PIXEL_RGB888,
                                          .turned = true};
    d->framebuffer_size = PAGES(NEXUS5_STRIDE * NEXUS5_HEIGHT) * PAGE_SIZE;
    return boot_handoff_screen(d, true);
}
