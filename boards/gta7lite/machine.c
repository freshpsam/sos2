#include "arm_machine.h"
#include "gta7lite.h"

static bool describe(struct machine *m, const struct platform_devices *d) {
    /* MT6765's GICv3 (Samsung's mt6765.dts): the distributor and the
     * redistributors' 2 MiB window, one 128 KiB frame per CPU; the virtual
     * timer's PPI 11 (INTID 27). TOPRGU, whose watchdog LK leaves running. */
    if (!d->gicv3) return false;
    m->timer = (struct timer_route){.distributor = 0x0c000000,
                                         .interrupt = 27,
                                         .gicv3 = true,
                                         .redistributor = 0x0c100000,
                                         .redistributor_size = 0x200000};
    if (!arm_map_device(m, 0x10007000, 0x1000)) return false;
    /* The touch screen (boards/gta7lite/touch.c): topckgen's and infracfg's
     * SPI clock controls, the GPIO pins, the external interrupt controller
     * that latches the touch interrupt, and SPI1. */
    if (!arm_map_device(m, 0x10000000, 0x2000) || !arm_map_device(m, 0x10005000, 0x1000) || !arm_map_device(m, 0x1000b000, 0x1000) ||
        !arm_map_device(m, 0x11010000, 0x1000))
        return false;
    /* The PMIC wrapper (boards/gta7lite/pmic.c) and the eMMC's MSDC0
     * (boards/gta7lite/emmc.c). */
    if (!arm_map_device(m, 0x1000d000, 0x1000) || !arm_map_device(m, 0x11230000, 0x10000)) return false;
    /* The USB controller and its PHY (boards/gta7lite/usb.c). */
    if (!arm_map_device(m, 0x11200000, 0x1000) || !arm_map_device(m, 0x11cc0000, 0x1000)) return false;
    /* Wi-Fi (boards/gta7lite/connsys.c and wifi_radio.c): the radio chip's pin
     * driving, SPM's power domains, BTIF, the connectivity subsystem with
     * Wi-Fi's registers, then its memory and Wi-Fi's DMA pool, which
     * gta7lite_handoff kept out of every allocation. */
    if (!arm_map_device(m, 0x10002000, 0x1000) || !arm_map_device(m, 0x10006000, 0x1000) || !arm_map_device(m, 0x1100c000, 0x1000) ||
        !arm_map_device(m, 0x18000000, 0x100000))
        return false;
    if (gta7lite_connsys_reserved() && (!arm_map_device(m, GTA7LITE_CONNSYS_EMI, GTA7LITE_CONNSYS_EMI_SIZE) ||
                                        !arm_map_device(m, GTA7LITE_WIFI_POOL, GTA7LITE_WIFI_POOL_SIZE)))
        return false;
    /* Standby (boards/gta7lite/mt6370.c and display.c): I2C5, where the
     * MT6370 charger and backlight driver answer; OVL0, OVL0_2L and DSI0. */
    if (!arm_map_device(m, 0x11016000, 0x1000) || !arm_map_device(m, 0x1400b000, 0x2000) || !arm_map_device(m, 0x14014000, 0x1000))
        return false;
    /* The speakers (boards/gta7lite/audio.c): the audio front end with the
     * part of its SRAM it plays from, and I2C3 for the amplifiers; the
     * keypad, whose Volume Up keys.c reads. */
    if (!arm_map_device(m, 0x11220000, 0x8000) || !arm_map_device(m, 0x1100f000, 0x1000) || !arm_map_device(m, 0x10010000, 0x1000))
        return false;
    /* The CPU clocks' PLLs in APMIXEDSYS (boards/gta7lite/cpu_clock.c). */
    if (!arm_map_device(m, 0x1000c000, 0x1000)) return false;
    /* MediaTek's boot-params buffer in SRAM, for restarting into download
     * mode (boards/gta7lite/board.c). */
    if (d->has_ram_console) {
        uint32_t start = d->ram_console_start & ~0xfffu;
        uint32_t end = (d->ram_console_start + d->ram_console_size + 0xfffu) & ~0xfffu;
        if (!arm_map_device(m, start, end - start)) return false;
    }
    return arm_map_device(m, m->timer.distributor, 0x10000) &&
           arm_map_device(m, m->timer.redistributor, m->timer.redistributor_size);
}

const struct arm_board arm_board = {
    .describe = describe, .clock_kind = RTC_UNIX, .read_clock = gta7lite_rtc_read,
};
