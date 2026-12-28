#include "redmi2.h"
#include "qcom/qup_i2c.h"
#include "soc.h"

/* Independently implemented from these protocol/hardware descriptions:
 * Linux msm8916-wingtech-wt88047.dts: edt,edt-ft5506, address 0x38, 720x1280.
 * Linux edt-ft5x06.c: standard 3-byte header + 6-byte records, ten contacts for
 * ft5506, event/id/coordinate fields and M06/EV identification exceptions.
 * FocalTech ft5x06.c: TD_STATUS lower nibble and ID 0xf end marker.
 * https://github.com/torvalds/linux/blob/master/arch/arm64/boot/dts/qcom/msm8916-wingtech-wt88047.dts
 * https://github.com/torvalds/linux/blob/master/drivers/input/touchscreen/edt-ft5x06.c
 * https://github.com/focaltech-systems/drivers-input-touchscreen-FTS_driver/blob/master/ft5x06.c
 * The capacitive keys below the display are contacts on row 1344, below the
 * 1280 display rows; the handset's own kernel passes them on as touches and
 * Android maps them to BACK, APP_SWITCH and HOME (ft5x06_ts.c, ft5x06_ts.kl).
 * Left to right the keys are Menu, Home and Back (handset reviews).
 * https://github.com/LineageOS/android_kernel_wingtech_msm8916/blob/lineage-17.1/drivers/input/touchscreen/ft5x06_ts.c
 * https://github.com/LineageOS/android_device_wingtech_wt88047/blob/lineage-17.1/keylayout/ft5x06_ts.kl
 * https://www.androidheadlines.com/2015/02/featured-review-xiaomi-redmi-2-prince-pauper.html
 *
 * The desktop follows a single pointer, and apps can request all contacts.
 * Of the keys, Home is reported: as a finger lands on it, for feedback
 * (REDMI2_TOUCH_KEY), and as a tap (REDMI2_TOUCH_HOME). No source gives the
 * keys' contact positions; Back is the right third of the row, as taps on
 * the handset confirmed, so Home is taken as the middle one.
 * Firmware model IDs are unreliable; successful reads establish a compatible
 * report layout, not an exact IC identity. M06 and the axis-swapped EV layout
 * are not silently treated as standard FT data. The only controller register
 * write is standby's hibernate request.
 *
 * Its supplies, pins and bus clock, also:
 * https://github.com/torvalds/linux/blob/master/arch/arm64/boot/dts/qcom/msm8916-pm8916.dtsi
 * https://github.com/torvalds/linux/blob/master/drivers/pinctrl/qcom/pinctrl-msm8916.c
 * https://github.com/torvalds/linux/blob/master/drivers/regulator/qcom_spmi-regulator.c
 * The boot firmware must leave the upstream PMIC supplies, XO and PCNOC
 * clock running, and permit application-processor access to these SPMI
 * channels and GCC/TLMM. No RPM vote is made here.
 */

enum {
    TOUCH_ADDRESS = 0x38,
    CONTACTS = 10,
    REPORT_BYTES = 3 + CONTACTS * 6,
    /* Idle and one-finger reports end within two records: read those first. */
    PREFIX_RECORDS = 2,
    SENSOR_WIDTH = 720,
    SENSOR_HEIGHT = 1280,
    /* Three keys share the width below the display: Menu, Home and Back. */
    HOME_KEY_LEFT = SENSOR_WIDTH / 3,
    HOME_KEY_RIGHT = SENSOR_WIDTH * 2 / 3,
    SAMPLE_INTERVAL_US = 8000,
    IDLE_INTERVAL_US = 50000,
    LOST_REPORT_US = 250000,
    RESET_FAILURES = 3,
    PAUSE_US = 5000000,
    /* FocalTech power mode register: 3 hibernates; a reset pulse wakes it. */
    PMODE_REGISTER = 0xa5,
    PMODE_HIBERNATE = 3,
    RESET_US = 5000,
    START_US = 300000,
    NO_CONTACT = 0xff,
    RESET_PIN = 12, /* active low */
    IRQ_PIN = 13,   /* active low */
    INPUT_PULLED_UP = 3,
    INPUT_PULLED_DOWN = 1,
    QUP5_ROOT = 0x01806000,
};

/* BLSP1 QUP5 on GPIO18/19. */
static struct qup_i2c touch_bus = {.base = 0x078b9000, .khz = 100};

struct touch_report {
    uint16_t active, off_panel;
    bool no_events;                    /* Padding carries no contact state, including no release. */
    unsigned count;                    /* Active contacts on the display. */
    uint16_t x[CONTACTS], y[CONTACTS]; /* On and off the display. */
};

static bool ready, suspended, wait_for_all_up, down, contacts_live;
static uint64_t start_after; /* After a reset: no reads before. */
static uint8_t tracked_id = NO_CONTACT;
/* A contact that began below the display, and whether it began on Home and
 * has stayed there with nothing on the display. */
static uint8_t key_id = NO_CONTACT;
static bool home;
static uint16_t present; /* Contacts in the last valid report. */
static unsigned failures;
static uint32_t display_width, display_height, pointer_x, pointer_y;
static uint64_t last_read, last_good_report;

/* A PM8916 regulator: its voltage selector here, and what was read of it. */
struct rail {
    unsigned ppid;
    uint8_t selector, enable, mode;
};

static bool rail_write(const struct rail *rail, uint8_t reg, uint8_t value) {
    uint8_t actual;
    return redmi2_pmic_write(rail->ppid, reg, value) &&
           redmi2_pmic_read(rail->ppid, reg, &actual) && actual == value;
}

static bool rail_inspect(struct rail *rail) {
    uint8_t type, subtype, voltage;
    if (!redmi2_pmic_read(rail->ppid, 4, &type) || !redmi2_pmic_read(rail->ppid, 5, &subtype) ||
        !redmi2_pmic_read(rail->ppid, 0x41, &voltage) ||
        !redmi2_pmic_read(rail->ppid, 0x45, &rail->mode) ||
        !redmi2_pmic_read(rail->ppid, 0x46, &rail->enable))
        return false;
    /* Only the ULT PLDO family uses the 1.75V + selector * 12.5mV table.
     * Reject NLDO and other PMIC types instead of assuming their encoding. */
    bool pldo = (subtype >= 0x08 && subtype <= 0x0b) || (subtype >= 0x28 && subtype <= 0x2a) ||
                subtype == 0x2d;
    if (type != 0x21 || !pldo) return false; /* unsupported PM8916 regulator type/subtype */
    /* Pin-controlled rails may already be live even when software-enable is
     * clear. Never retune a shared active display/IO supply or bypass mode. */
    return !(rail->enable & 0x8f) || (voltage == rail->selector && !(rail->mode & 0x20));
}

static bool rail_enable(struct rail *rail) {
    if (rail->enable & 0x80)
        return true; /* Keep live supply voltage and mode exactly as inherited. */
    if (!(rail->enable & 0x0f)) {
        /* This rail is disabled, so set voltage and normal mode before enable.
         * HPM/AUTO/BYPASS bits are owned; other mode bits remain unchanged. */
        if (!rail_write(rail, 0x41, rail->selector) ||
            !rail_write(rail, 0x45, (rail->mode & ~0xe0u) | 0x80))
            return false;
    }
    return rail_write(rail, 0x46, rail->enable | 0x80);
}

/* The controller in reset, or out of it. */
static bool hold_reset(bool held) {
    return set_bits(REDMI2_PIN(RESET_PIN) + PIN_IO, PIN_OUT, held ? 0 : PIN_OUT);
}

/* The controller's supplies and pins and the bus's clock on, then the
 * controller started. */
static bool start_hardware(void) {
    /* Check both shared supplies before changing either one: SID 1's L6, at
     * 1.8 V, and L17, at 2.85 V. */
    struct rail io = {.ppid = 0x145, .selector = 4}, vcc = {.ppid = 0x150, .selector = 88};
    if (!rail_inspect(&io) || !rail_inspect(&vcc)) return false;

    /* Assert reset before enabling the output driver or altering the
     * supplies. Both I2C pins use alternate function 2, 2 mA and no pulls. */
    if (!hold_reset(true) || !redmi2_pin(RESET_PIN, PIN_OUTPUT) ||
        !redmi2_pin(IRQ_PIN, INPUT_PULLED_UP) || !redmi2_pin(18, 2 << 2) ||
        !redmi2_pin(19, 2 << 2))
        return false;

    /* EDT/Focaltech sequence: IOVCC first, >10us, then VCC, reset held at least
     * 5ms, release, 300ms startup. No supply is disabled on a partial failure:
     * L6/L17 are also used by the inherited display. Reassert reset on failure. */
    bool ok = rail_enable(&io);
    if (ok) {
        delay_us(20);
        ok = rail_enable(&vcc) && redmi2_qup_clock(QUP5_ROOT);
    }
    if (ok) {
        delay_us(RESET_US);
        ok = hold_reset(false);
    }
    if (ok) delay_us(START_US);
    else (void)hold_reset(true);
    return ok;
}

static bool ep0_prefix(const uint8_t *bytes) {
    return (bytes[0] == 'E' || bytes[0] == 'e') && (bytes[1] == 'P' || bytes[1] == 'p') &&
           bytes[2] == '0';
}

static bool empty_record(const uint8_t *record) {
    for (unsigned i = 0; i < 6; ++i)
        if (record[i]) return false;
    return true;
}

static bool padding_report(const uint8_t *raw, unsigned slots) {
    if (raw[0]) return false;
    for (unsigned i = 1; i < 3 + slots * 6; ++i)
        if (raw[i] != 0xff) return false;
    return true;
}

enum { DECODE_BAD, DECODE_OK, DECODE_SHORT };

/* Decode a report of which the first `slots` records were read. DECODE_SHORT
 * means those records cannot settle it, and the complete report is needed. */
static int decode_records(const uint8_t *raw, unsigned slots, struct touch_report *report) {
    *report = (struct touch_report){0};
    /* Device-mode bits 6:4 select normal/factory operation. */
    if (raw[0] & 0x70) return DECODE_BAD; /* controller not in normal mode */
    /* All-padding form matching the observed WT88047 startup prefix. Linux
     * skips reserved/ID15 records and preserves existing contact slots; it
     * does not turn them into releases. Require the entire report, not just
     * its prefix. */
    if (padding_report(raw, slots)) {
        if (slots < CONTACTS) return DECODE_SHORT;
        report->no_events = true;
        return DECODE_OK;
    }
    unsigned expected = raw[2] & 0x0f;
    if (expected > CONTACTS) return DECODE_BAD; /* contact count exceeds ten */
    uint16_t seen = 0;
    unsigned declared = 0; /* Active contacts on or off the display. */
    for (unsigned slot = 0; slot < CONTACTS; ++slot) {
        if (slot == slots) return DECODE_SHORT;
        const uint8_t *record = raw + 3 + slot * 6;
        unsigned type = record[0] >> 6, id = record[2] >> 4;
        if (id == 0x0f) break;
        /* Some firmware zero-fills unused slots. A zero DOWN/id0 is only
         * padding once all declared contacts have already been accounted for. */
        if (declared == expected && empty_record(record)) break;
        /* A reserved event cannot establish an all-up transition. Treat it as
         * uncertain data so that a malformed release cannot become a click. */
        if (type == 3) return DECODE_BAD;         /* reserved contact event */
        if (id >= CONTACTS) return DECODE_BAD;    /* contact ID exceeds nine */
        if (seen & (1u << id)) return DECODE_BAD; /* duplicate contact ID */
        seen |= (uint16_t)(1u << id);
        if (type == 1) continue; /* UP coordinates are unspecified; retain last position. */
        uint16_t x = (uint16_t)(((record[0] & 0x0f) << 8) | record[1]);
        uint16_t y = (uint16_t)(((record[2] & 0x0f) << 8) | record[3]);
        ++declared;
        report->x[id] = x;
        report->y[id] = y;
        /* Contacts beyond the display, such as the capacitive keys below it, are
         * valid reports but never pointer contacts. Rejecting them as malformed
         * would reset the controller once a key is held for three samples. */
        if (x >= SENSOR_WIDTH || y >= SENSOR_HEIGHT) {
            report->off_panel |= (uint16_t)(1u << id);
            continue;
        }
        report->active |= (uint16_t)(1u << id);
        ++report->count;
    }
    return declared == expected ? DECODE_OK : DECODE_BAD;
}

static uint32_t scale_coordinate(uint16_t value, uint32_t extent, uint32_t sensor_extent) {
    return (uint32_t)((uint64_t)value * (extent - 1) / (sensor_extent - 1));
}

static struct touch_point report_point(const struct touch_report *report, unsigned id) {
    return (struct touch_point){
        scale_coordinate(report->x[id], display_width, SENSOR_WIDTH),
        scale_coordinate(report->y[id], display_height, SENSOR_HEIGHT)
    };
}

/* On the Home key; Menu and Back are unused. */
static bool on_home(uint16_t x, uint16_t y) {
    return y >= SENSOR_HEIGHT && x >= HOME_KEY_LEFT && x < HOME_KEY_RIGHT;
}

/* No gesture until every finger has lifted: whether that ended the pointer's. */
static bool drop_gesture(void) {
    bool had_pointer = down;
    down = home = false;
    tracked_id = key_id = NO_CONTACT;
    wait_for_all_up = true;
    return had_pointer;
}

static enum redmi2_touch cancel(struct pointer_event *event) {
    if (!drop_gesture()) return REDMI2_TOUCH_NONE;
    *event = (struct pointer_event){.x = pointer_x, .y = pointer_y, .cancelled = true};
    return REDMI2_TOUCH_POINTER;
}

static enum redmi2_touch lost_report(struct pointer_event *event, struct touch_frame *frame) {
    contacts_live = false;
    if (frame) frame->state = TOUCH_FRAME_LOST;
    return cancel(event);
}

/* A reset pulse, as edt-ft5x06 gives it: 5 ms, then 300 ms for the
 * controller to start before it is read again. */
static void reset_controller(void) {
    uint64_t start = time_us();
    (void)hold_reset(true);
    while (time_us() - start < RESET_US) { }
    (void)hold_reset(false);
    start_after = time_us() + START_US;
}

/* A lost or invalid report cancels the gesture; the third in a row, and
 * every third after it, starts the bus and the controller again, with a
 * pause once that has not helped. */
static enum redmi2_touch bad_report(struct pointer_event *event, struct touch_frame *frame) {
    if (++failures % RESET_FAILURES == 0) {
        (void)qup_i2c_init(&touch_bus);
        reset_controller();
        if (failures > RESET_FAILURES) start_after += PAUSE_US;
    }
    return lost_report(event, frame);
}

static bool start(void) {
    if (!start_hardware() || !qup_i2c_init(&touch_bus)) return false;
    uint8_t name[22], identity[3] = {0};
    if (!qup_i2c_read(&touch_bus, TOUCH_ADDRESS, 0xbb, name, sizeof(name))) return false;
    if (ep0_prefix(name + 1)) return false; /* EDT M06 report protocol: unsupported */
    if (!ep0_prefix(name)) {
        if (!qup_i2c_read(&touch_bus, TOUCH_ADDRESS, 0xa6, identity, 2) ||
            !qup_i2c_read(&touch_bus, TOUCH_ADDRESS, 0xa8, identity + 2, 1))
            return false;
        /* Linux's Evervision FT5726 variant has reversed coordinate order. */
        if (identity[2] == 0x59) return false;
    }
    /* Match Linux's post-identification dummy register-0 read. EP0700MLP1 is
     * documented to return bogus data on its first register access. Its value
     * and a failed transfer are discarded; the full report below must pass. */
    uint8_t dummy = 0;
    (void)qup_i2c_read(&touch_bus, TOUCH_ADDRESS, 0, &dummy, 1);
    uint8_t bytes[REPORT_BYTES];
    struct touch_report report;
    if (!qup_i2c_read(&touch_bus, TOUCH_ADDRESS, 0x00, bytes, sizeof(bytes)) ||
        decode_records(bytes, CONTACTS, &report) != DECODE_OK)
        return false;
    last_read = last_good_report = time_us();
    present = (uint16_t)(report.active | report.off_panel);
    wait_for_all_up = report.no_events || present;
    return true;
}

bool redmi2_touch_init(uint32_t width, uint32_t height) {
    display_width = width;
    display_height = height;
    return ready = start();
}

void redmi2_touch_cancel(void) {
    contacts_live = false;
    (void)drop_gesture();
}

void redmi2_touch_suspend(struct pointer_event *event) {
    if (event) *event = (struct pointer_event){.cancelled = true};
    if (suspended) return;
    suspended = true;
    if (!ready) return;
    redmi2_touch_cancel();
    /* A scanning controller draws power all standby. Hibernate it, as Linux's
     * edt-ft5x06 suspend does. Like Linux, wake resets it even if the request
     * reported a failure: the bytes may have reached the controller before
     * the error. */
    (void)qup_i2c_write(&touch_bus, TOUCH_ADDRESS, PMODE_REGISTER, PMODE_HIBERNATE);
    /* Then held in reset until waking, whose reset pulse ends it, as Linux's
     * power-off suspend asserts reset before cutting the supply: hibernated
     * but out of reset it still drew about 1 mA. Its supply (L17, shared with
     * the panel and motion sensor) goes off while the chip sleeps (rails.c).
     * Its interrupt line is pulled down, as the vendor's suspend pins leave
     * it: the controller no longer holds it up. */
    (void)hold_reset(true);
    (void)redmi2_pin(IRQ_PIN, INPUT_PULLED_DOWN);
}

void redmi2_touch_resume(void) {
    if (!suspended) return;
    suspended = false;
    if (!ready) return;
    (void)redmi2_pin(IRQ_PIN, INPUT_PULLED_UP);
    reset_controller(); /* Leaves hibernation. */
    /* Off-screen time cannot extend a gesture or count as a report timeout.
     * Polling begins with a fresh interval, and only actual all-up data may
     * end the release wait. Preserve any existing failure state. */
    last_read = last_good_report = start_after;
}

enum redmi2_touch redmi2_touch_poll(struct pointer_event *event, struct touch_frame *frame) {
    if (!ready || suspended) return REDMI2_TOUCH_NONE;
    uint64_t timestamp = time_us();
    if (timestamp < start_after) return REDMI2_TOUCH_NONE;
    bool holding = down || key_id != NO_CONTACT || (frame && contacts_live);
    if (holding && timestamp - last_good_report > LOST_REPORT_US) return lost_report(event, frame);
    uint64_t elapsed = timestamp - last_read;
    if (elapsed < SAMPLE_INTERVAL_US) return REDMI2_TOUCH_NONE;
    if (!holding && !wait_for_all_up && (read32(REDMI2_PIN(IRQ_PIN) + PIN_IO) & PIN_IN) &&
        elapsed < IDLE_INTERVAL_US)
        return REDMI2_TOUCH_NONE;

    uint8_t bytes[REPORT_BYTES];
    struct touch_report report;
    /* A 100 kHz read of the whole report busy-waits CPU 0 for about 6 ms.
     * Read one more record while tracking two fingers to leave room for the
     * terminator. A short prefix is replaced by one complete transaction. */
    unsigned prefix = PREFIX_RECORDS;
    if (frame && (present & (present - 1))) ++prefix;
    bool read_ok = qup_i2c_read(&touch_bus, TOUCH_ADDRESS, 0x00, bytes, 3 + prefix * 6);
    int decoded = read_ok ? decode_records(bytes, prefix, &report) : DECODE_BAD;
    if (decoded == DECODE_SHORT) {
        read_ok = qup_i2c_read(&touch_bus, TOUCH_ADDRESS, 0x00, bytes, sizeof(bytes));
        decoded = read_ok ? decode_records(bytes, CONTACTS, &report) : DECODE_BAD;
    }
    /* Rate-limit from completion, not the start of a possibly slow transaction. */
    last_read = time_us();
    if (decoded != DECODE_OK) return bad_report(event, frame);
    /* A read may begin within the gesture deadline and finish after it. Do
     * not let even valid all-up data turn that uncertain gap into a click.
     * Failed/malformed reads above retain their failure-counting behavior. */
    if (holding && last_read - last_good_report > LOST_REPORT_US) return lost_report(event, frame);
    /* No contact update: do not release, synchronize, forgive earlier errors,
     * or extend the last valid report's deadline for an outstanding gesture. */
    if (report.no_events) return REDMI2_TOUCH_NONE;
    last_good_report = last_read;
    failures = 0;
    uint16_t contacts = (uint16_t)(report.active | report.off_panel);
    uint16_t appeared = (uint16_t)(contacts & ~present);
    present = contacts;
    contacts_live = contacts != 0;
    /* The legacy pointer can end when its finger lifts before the others.
     * The full report remains valid for the app that owns those contacts. */
    if (frame) {
        frame->state = TOUCH_FRAME_REPORT;
        frame->active = report.active;
        frame->off_panel = report.off_panel;
        for (unsigned id = 0; id < CONTACTS; ++id)
            if (report.active & (1u << id)) frame->points[id] = report_point(&report, id);
    }
    if (wait_for_all_up) {
        if (!contacts) wait_for_all_up = false;
        return REDMI2_TOUCH_NONE;
    }
    if (key_id != NO_CONTACT) {
        uint16_t bit = (uint16_t)(1u << key_id);
        /* A finger that slides from the keys onto the display is neither. */
        if (report.active & bit) return cancel(event);
        if (!(report.off_panel & bit)) {
            bool tapped = home && !report.count;
            key_id = NO_CONTACT;
            home = false;
            if (tapped) return REDMI2_TOUCH_HOME;
        } else if (report.count || on_home(report.x[key_id], report.y[key_id]) != home) {
            home = false;
        }
    } else if (!down && !report.count) {
        /* A key press starts with a new contact and nothing on the display, so
         * a palm resting on the keys during a gesture never becomes one. */
        uint16_t keys = (uint16_t)(appeared & report.off_panel);
        for (uint8_t id = 0; keys && id < CONTACTS; ++id)
            if (keys & (1u << id)) {
                key_id = id;
                home = on_home(report.x[id], report.y[id]);
                return home ? REDMI2_TOUCH_KEY : REDMI2_TOUCH_NONE;
            }
    }
    if (down) {
        /* A finger that slides off the display never completes a click. */
        if (report.off_panel & (1u << tracked_id)) return cancel(event);
        if (!report.count) {
            down = false;
            tracked_id = NO_CONTACT;
            *event = (struct pointer_event){.x = pointer_x, .y = pointer_y};
            return REDMI2_TOUCH_POINTER;
        }
        if (!(report.active & (1u << tracked_id))) return cancel(event);
    } else {
        if (!report.count) return REDMI2_TOUCH_NONE;
        for (tracked_id = 0; tracked_id < CONTACTS; ++tracked_id)
            if (report.active & (1u << tracked_id)) break;
    }
    struct touch_point point =
        frame ? frame->points[tracked_id] : report_point(&report, tracked_id);
    uint32_t x = point.x, y = point.y;
    bool changed = !down || x != pointer_x || y != pointer_y;
    pointer_x = x;
    pointer_y = y;
    down = true;
    if (!changed) return REDMI2_TOUCH_NONE;
    *event = (struct pointer_event){.x = x, .y = y, .down = true};
    return REDMI2_TOUCH_POINTER;
}
