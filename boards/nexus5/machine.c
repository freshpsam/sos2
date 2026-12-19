#include "arm_machine.h"
#include "nexus5.h"

static bool describe(struct machine *m, const struct platform_devices *d) {
    if (!d->nexus5_hammerhead || !d->has_framebuffer) return false;
    /* MSM8974's QGIC2 and the virtual timer's PPI 4 (INTID 20), from Google's
     * hammerhead msm8974.dtsi and Linux's qcom-msm8974.dtsi. */
    m->timer = (struct timer_route){0xf9000000, 0xf9002000, 20, true};
    static const struct machine_mapping phone[] = {
        {0xfd8c0000, 0x6000},  /* MMCC: display and GPU clocks and power, the vibrator's PWM */
        {0xfdb00000, 0x20000}, /* the Adreno 330 and its SMMU (gpu.c) */
        {0xfdd00000, 0x4000},  /* OCMEM's controller and data mover: GPU tile memory (gpu.c) */
        {0xfec00000, 0x100000}, /* the GPU's megabyte of OCMEM, cleared between pages */
        {0xfd900000, 0x23000}, /* MDSS: MDP 1.2, the splash's CTL and DSI0 (display.c) */
        {0xfc4cf000, 0x1000},  /* SPMI arbiter core, channel 0: PM8941 (pmic.c) */
        {0xf9a55000, 0x1000},  /* ChipIdea USB controller: the fastboot link (usb.c) */
        {0x02600000, 0x10000}, /* its queue heads and buffers, RAM kept uncached */
        {0xfc400000, 0x2000},  /* GCC: the USB controller's and I2C buses' clocks */
        {0xf9923000, 0x2000},  /* BLSP1 QUP1, QUP2: the battery's and touch screen's I2C */
        {0xf9967000, 0x1000},  /* BLSP2 QUP5: the backlight's I2C bus */
        {0xfd511000, 0x1000},  /* TLMM GPIO 0-145: the touch screen's and Wi-Fi's pins */
        {0xfd512000, 0x1000},  /* TLMM SDC pad control: SDC2's, Wi-Fi's bus */
        {0xf98a4000, 0x1000},  /* SDCC2 and its SDHCI: the Wi-Fi chip's SDIO (sdio.c) */
        {0xf9824000, 0x1000},  /* SDCC1 and its SDHCI: the eMMC (emmc.c) */
        {0xfe805000, 0x1000},  /* IMEM: the restart reason the bootloader reads */
        {0xf9010000, 0x10000}, /* APCS: its clock control, the L2's SAW2 and HFPLL */
        {0xf9088000, 0x40000}, /* each CPU's ACC, SAW2 and HFPLL (n at 0x10000 n) */
        {0xfc4b8000, 0x1000},  /* QFPROM: the CPUs' speed and voltage bins, TSENS's calibration */
        {0xfc4ab000, 0x1000},  /* MPM2 PS_HOLD: dropped to restart */
        {0xfc4a8000, 0x2000},  /* TSENS: the cores' temperatures (thermal.c) */
        {0x0fa00000, 0x200000}, /* shared memory with the RPM (rpm.c), in the firmware hole */
        {0xfc428000, 0x4000},  /* the RPM's message RAM: its request channel */
        {0x0dc00000, 0x1400000}, /* the audio DSP's firmware, until TrustZone takes it (adsp.c) */
        {0xfd484000, 0x1000},  /* TCSR's hardware mutexes: shared memory allocation (rpm.c) */
        {0xfe12f000, 0x2000},  /* SLIMbus: its version and this processor's NGD (slimbus.c) */
    };
    for (unsigned i = 0; i < sizeof(phone) / sizeof(phone[0]); ++i)
        if (!arm_map_device(m, phone[i].start, phone[i].size)) return false;
    return arm_map_gicv2(m);
}

static const char *restart(void) { nexus5_restart(false); }

const struct arm_board arm_board = {
    .describe = describe, .clock_kind = RTC_PMIC, .read_clock = nexus5_rtc_read,
    .restart = restart,
};
