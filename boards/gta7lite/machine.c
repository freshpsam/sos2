#include "arm/arm.h"
#include "gta7lite.h"

/* MT6765's GICv3 (Samsung's mt6765.dts): the distributor and the
 * redistributors' 2 MiB window, one 128 KiB frame per CPU; the virtual
 * timer's PPI 11 (INTID 27). */
enum { GICD = 0x0c000000, GICR = 0x0c100000, GICR_SIZE = 0x200000 };

static const struct machine_mapping devices[] = {
    {GICD, 0x10000},
    {GICR, GICR_SIZE},
    {0x10007000, 0x1000},   /* TOPRGU, whose watchdog LK leaves running */
    {0x10000000, 0x2000},   /* topckgen and infracfg: clocks */
    {0x10005000, 0x1000},   /* the GPIO pins */
    {0x1000b000, 0x1000},   /* the external interrupt controller, latching the touch interrupt */
    {0x11010000, 0x1000},   /* SPI1: the touch screen (touch.c) */
    {0x1000d000, 0x1000},   /* the PMIC wrapper (pmic.c) */
    {0x11230000, 0x10000},  /* MSDC0: the eMMC (emmc.c) */
    {0x11200000, 0x1000},   /* the USB controller (usb.c, usb_host.c) */
    {0x11cc0000, 0x1000},   /* and its PHY */
    {0x10002000, 0x1000},   /* Wi-Fi (connsys.c, wifi.c): the radio chip's pin driving, */
    {0x10006000, 0x1000},   /* SPM's power domains, */
    {0x1100c000, 0x1000},   /* BTIF, */
    {0x18000000, 0x100000}, /* and the connectivity subsystem with Wi-Fi's registers */
    {0x11016000, 0x1000},   /* I2C5: the MT6370 charger and backlight driver (mt6370.c) */
    {0x1400b000, 0x2000},   /* OVL0 and OVL0_2L (display.c) */
    {0x14014000, 0x1000},   /* DSI0 */
    {0x11220000, 0x8000},   /* the audio front end and the SRAM it plays from (audio.c) */
    {0x1100f000, 0x1000},   /* I2C3: the speakers' amplifiers */
    {0x10010000, 0x1000},   /* the keypad: Volume Up (pmic.c) */
    {0x1000c000, 0x1000},   /* APMIXEDSYS: the CPU clocks' PLLs (cpu_clock.c) */
};

/* Wi-Fi's memory and its DMA pool, which gta7lite_handoff kept out of every
 * allocation, and MediaTek's boot-params buffer in SRAM, for restarting into
 * download mode (board.c). */
static bool map_more(const struct platform_devices *d) {
    if (!d->gicv3) return false;
    if (gta7lite_connsys_reserved() &&
        (!arm_map_device(GTA7LITE_CONNSYS_EMI, GTA7LITE_CONNSYS_EMI_SIZE) ||
         !arm_map_device(GTA7LITE_WIFI_POOL, GTA7LITE_WIFI_POOL_SIZE)))
        return false;
    uint32_t start = d->ram_console_start & ~0xfffu;
    uint32_t end = (d->ram_console_start + d->ram_console_size + 0xfffu) & ~0xfffu;
    return !d->ram_console_size || arm_map_device(start, end - start);
}

const struct arm_board arm_board = {
    .timer = {.distributor = GICD, .interrupt = 27, .redistributor = GICR,
              .redistributor_size = GICR_SIZE},
    .devices = devices, .device_count = sizeof(devices) / sizeof(*devices), .map_more = map_more,
    .clock_kind = RTC_UNIX, .read_clock = gta7lite_rtc_read,
};
