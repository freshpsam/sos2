#include "redmi2.h"
#include "soc.h"
#include "qcom/qup_i2c.h"

/* Devices SOS2 does not use, left as the boot chain leaves them, put into
 * their lowest-power state once at boot, as their Linux drivers leave them
 * when idle:
 * - the motion sensor, an InvenSense MPU6880 (vendor device tree: "invn,
 *   mpu6050" at 0x68 on BLSP1 QUP2, GPIO 6/7; supply L17, the panel's). The
 *   MPU-6500 family powers up awake with its gyroscope and accelerometer
 *   running, a few mA (PWR_MGMT_1 0x01): it gets SLEEP (0x40), as
 *   inv_mpu6050 sets it when idle, after WHO_AM_I names an InvenSense part,
 *   and again after each standby, whose whole-chip sleeps turn L17 off. Its
 *   bus then stops its clock. The light sensor and magnetometer on that bus
 *   power up in standby;
 * - the power domains of the video codec, JPEG encoder and camera (Venus,
 *   JPEG, VFE), switched off as Linux switches off any unused domain at boot
 *   (genpd_power_off_unused): their clocks first, then the waits gdsc.c sets
 *   and the collapse request, unless the hardware controls the domain;
 * - the USB controller and its PHY (usb_host.c), again as each standby
 *   begins;
 * - unused devices' pins, set as the vendor kernel's sleep states leave
 *   them (msm8916-pinctrl.dtsi and the WT88047's board files): the cameras'
 *   resets, standbys and clocks, the key backlight's enable, the flash, the
 *   LED controller's I2C, the magnetometer's reset, the IMU's interrupt, the
 *   SD card's detect and pads, and the boot chain's debug UART (the codec's
 *   PDM link and the amplifiers' enables are audio.c's).
 * Addresses: Linux gcc-msm8916.c, pinctrl-msm8916.c (blsp_i2c2 is function
 * 3), msm8916.dtsi. */
enum {
    QUP2_ROOT = 0x01803000,
    QUP2_BRANCH = 0x01803010,
    I2C2_FUNCTION = 3 << 2,
    IMU = 0x68,
    WHO_AM_I = 0x75,
    PWR_MGMT_1 = 0x6b,
    SLEEP = 0x40,
    INT_PIN_CFG = 0x37,
    INT_ENABLE = 0x38,
    WAIT_US = 10000,
};
static struct qup_i2c sensors = {.base = 0x078b6000, .khz = 100};

/* As redmi2_qup_clock, but for a branch closer to its root and longer waits;
 * then the pins. */
static bool sensor_bus(void) {
    return set_bits(BRANCH_VOTE, BLSP_AHB_VOTE, BLSP_AHB_VOTE) &&
           wait_bits(BLSP_AHB, CLOCK_OFF, 0, WAIT_US) && redmi2_root(QUP2_ROOT, 1, WAIT_US) &&
           redmi2_branch(QUP2_BRANCH, true, WAIT_US) && redmi2_pin(6, I2C2_FUNCTION) &&
           redmi2_pin(7, I2C2_FUNCTION) && qup_i2c_init(&sensors);
}

static bool imu_sleep(void) {
    if (!sensor_bus()) return false;
    uint8_t id = 0, power = 0;
    bool ok = qup_i2c_read(&sensors, IMU, WHO_AM_I, &id, 1);
    /* InvenSense MPU-6000/6050 (0x68), 6500 (0x70), 9250 (0x71), 9255 (0x73),
     * 6515 (0x74), 6880 (0x78). */
    if (ok && id != 0x68 && id != 0x70 && id != 0x71 && id != 0x73 && id != 0x74 && id != 0x78)
        ok = false;
    else if (ok) {
        /* Its interrupt as at reset, push-pull active high and off, so the
         * line rests low on the pin's pull-down whatever a previous OS set;
         * sleep is tried even if this does not take. */
        (void)qup_i2c_write(&sensors, IMU, INT_ENABLE, 0);
        (void)qup_i2c_write(&sensors, IMU, INT_PIN_CFG, 0);
        if (qup_i2c_read(&sensors, IMU, PWR_MGMT_1, &power, 1) && !(power & SLEEP))
            ok = qup_i2c_write(&sensors, IMU, PWR_MGMT_1, SLEEP) &&
                 qup_i2c_read(&sensors, IMU, PWR_MGMT_1, &power, 1) && (power & SLEEP);
        else ok = (power & SLEEP) != 0;
    }
    (void)redmi2_branch(QUP2_BRANCH, false, WAIT_US);
    return ok;
}

/* gcc-msm8916.c's venus_gdsc, jpeg_gdsc and vfe_gdsc, with the clocks in
 * each domain. */
static const struct domain {
    uint32_t gdscr, branch[7];
} domains[] = {
    {0x0184c018, {0x0184c01c, 0x0184c020, 0x0184c024}}, /* Venus */
    {0x0185701c, {0x01857020, 0x01857024, 0x01857028}}, /* JPEG */
    {0x01858034,
     {0x01858038, 0x0185803c, 0x01858040, 0x01858044, 0x01858048, 0x01858050,
      0x0185600c}}, /* VFE */
};

enum {
    PWR_ON = 1u << 31,
    HW_CONTROL = 1u << 1,
    SW_COLLAPSE = 1,
    GDSC_FIELDS = 0x00fff007,
    GDSC_WAITS = 0x00282000,
    COLLAPSE_US = 1500
};

static void domains_off(void) {
    for (unsigned i = 0; i < sizeof(domains) / sizeof(domains[0]); ++i) {
        const struct domain *d = &domains[i];
        uint32_t gdscr = read32(d->gdscr);
        if (!(gdscr & PWR_ON) || (gdscr & HW_CONTROL)) continue;
        bool off = true;
        for (unsigned b = 0; off && b < 7 && d->branch[b]; ++b)
            off = redmi2_branch(d->branch[b], false, WAIT_US);
        if (off) {
            write32(d->gdscr, (gdscr & ~(uint32_t)GDSC_FIELDS) | GDSC_WAITS | SW_COLLAPSE);
            (void)wait_bits(d->gdscr, PWR_ON, 0, COLLAPSE_US);
        }
    }
}

enum {
    SDC2_PADS = 0x01109000,
    SDC2_MASK = 0xdfff,
    SDC2_SLEEP = 0x1e00
};

static const struct pin {
    uint8_t gpio;
    uint16_t cfg;
} pins[] = {
    {26,0x001},{27,0x001}, /* camera clocks: input, pulled down */
    {28,0x201},{33,0x201},{34,0x201},{35,0x201},{120,0x201}, /* camera resets, standbys: low */
    {29,0x004},{30,0x004}, /* camera I2C (CCI) */
    {119,0x200}, /* key backlight enable: low */
    {31,0x001},{32,0x001}, /* flash */
    {22,0x008},{23,0x008}, /* LED controller I2C (QUP6) */
    {36,0x001},{115,0x001}, /* magnetometer reset, IMU interrupt */
    {38,0x001}, /* SD card detect */
    {4,0x001},{5,0x001}, /* debug UART */
};

static void pins_idle(void) {
    for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); ++i) {
        uintptr_t pin = REDMI2_PIN(pins[i].gpio);
        if (pins[i].cfg & PIN_OUTPUT)
            update32(pin + PIN_IO, PIN_OUT, 0); /* the level before the enable */
        update32(pin, PIN_FIELDS, pins[i].cfg);
    }
    update32(SDC2_PADS, SDC2_MASK, SDC2_SLEEP);
}

void redmi2_idle_devices_init(void) {
    domains_off();
    redmi2_usb_host_off();
    pins_idle();
    (void)imu_sleep();
}

/* After a standby the motion sensor may have lost its supply (L17 goes off
 * while the chip sleeps, rails.c): it then powers up running, and answers
 * 100 ms after its supply rises (the MPU-6500 family's start-up time for
 * register access). Sleep is tried 150 ms after the wake, then every 250 ms,
 * four times at most; one already asleep only has its state read. */
enum { IMU_START_US = 150000, IMU_RETRY_US = 250000, IMU_TRIES = 4 };

static uint64_t imu_due;
static unsigned imu_tries;

void redmi2_idle_devices_wake(void) {
    imu_due = time_us() + IMU_START_US;
    imu_tries = IMU_TRIES;
}

void redmi2_idle_devices_poll(void) {
    if (!imu_tries || time_us() < imu_due) return;
    --imu_tries;
    if (imu_sleep()) imu_tries = 0;
    else imu_due = time_us() + IMU_RETRY_US;
}
