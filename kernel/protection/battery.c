#include "battery.h"
#include "fs.h"
#include "machine.h"
#include "sha256.h"
#include "wire.h"
#ifdef SOS2_BOARD_REDMI2
#include "redmi2_battery.h"
#define board_battery_read redmi2_battery_read
#define board_battery_cell (&redmi2_battery_cell)
#elif defined(SOS2_BOARD_GTA7LITE)
#include "gta7lite.h"
#define board_battery_read gta7lite_battery_read
#define board_battery_cell (&gta7lite_battery_cell)
#elif defined(SOS2_BOARD_NEXUS5)
#include "nexus5.h"
#define board_battery_read nexus5_battery_read
#endif
/* The battery icon's level and charger, read every 30 s with the screen on,
 * at once when it comes on, and never while it is off, when nothing shows
 * them. A reading that fails leaves the icon as it was, until three in a
 * row have. The Redmi 2's and the tablet's level is the charge counted from
 * their cells' voltage; the Nexus 5's is its gauge's, steadied. */
enum { POLL_US = 30000000 };
static struct battery_view view;
static uint64_t next_poll;
static bool standby;

#ifdef board_battery_cell
/* The charge of a cell known only by its voltage, counted as Qualcomm's
 * voltage-mode BMS counts it. A reading falls short of the open-circuit
 * voltage of the charge counted so far by the current times the cell's
 * resistance, so the difference gives the current, which the time since the
 * last reading takes from the charge, or on a charger adds to it. A count
 * too high reads a larger current, which takes more, and one too low a
 * smaller: it settles where the readings agree with it. Loads that come and
 * go average out instead of moving the level, which steps a point at a time
 * as the charge goes. Standby, never read, takes the device's standby
 * current.
 * The first 2.5 minutes set the starting charge from the highest reading,
 * the lightest load, with that load added back; on a charger from the
 * lowest, with a charge current taken off while it charges, and full once it
 * has stopped near full voltage. A moving count is kept in the settings
 * every 5 minutes on the service worker, and a start within 15 minutes of
 * the last takes it up again, less the lightest load for the time between,
 * whatever restarted the device. */
enum {
    START_US = 150000000,
    KEEP_US = 300000000,
    DRAW_MAX_MA = 3000,   /* a reading of more is taken as this, */
    CHARGE_MAX_MA = 2500, /* and a charge current of more as this */
    KEPT_S = 900,
    /* "SOBT", version 1, capacity mAh, charge uAh, RTC seconds and a CRC32. */
    KEPT_BYTES = 24,
};

static struct {
    bool known, starting, shown_set;
    unsigned shown;
    int32_t current_ua; /* the last reading's: positive drawn, negative charging */
    int64_t charge_uah, kept_uah;
    uint64_t at, start_until, kept_at, standby_since, standby_us;
} gauge;

static int64_t full_uah(void) { return (int64_t)board_battery_cell->capacity_mah * 1000; }

/* The open-circuit voltage at a charge, linear between the table's 5%. */
static int64_t ocv_at(int64_t charge) {
    const uint16_t *ocv = board_battery_cell->ocv;
    int64_t full = full_uah();
    if (charge >= full) return ocv[0];
    if (charge <= 0) return ocv[20];
    int64_t steps = (full - charge) * 20;
    unsigned i = (unsigned)(steps / full);
    return ocv[i] - (ocv[i] - ocv[i + 1]) * (steps % full) / full;
}

/* The charge at an open-circuit voltage, linear between the table's 5%. */
static int64_t charge_at(int64_t millivolts) {
    const uint16_t *ocv = board_battery_cell->ocv;
    int64_t full = full_uah();
    if (millivolts >= ocv[0]) return full;
    for (unsigned i = 1; i < 21; ++i)
        if (millivolts >= ocv[i])
            return full * (20 - i) / 20 +
                   full * (millivolts - ocv[i]) / (20 * (ocv[i - 1] - ocv[i]));
    return 0;
}

static bool start_kept(void) {
    const struct battery_cell *cell = board_battery_cell;
    unsigned char data[KEPT_BYTES];
    uint32_t now;
    if (fs_settings_read(FS_SETTING_BATTERY, data, sizeof(data)) != KEPT_BYTES ||
        memcmp(data, "SOBT", 4) || le32(data + 4) != 1 || le32(data + 8) != cell->capacity_mah ||
        le32(data + 12) > full_uah() || le32(data + 20) != crc32_ieee(data, 20) ||
        !rtc_read(&now) || now < le32(data + 16) || now - le32(data + 16) > KEPT_S)
        return false;
    int64_t spent = (int64_t)cell->light_ma * 1000 * (now - le32(data + 16)) / 3600;
    gauge.charge_uah = le32(data + 12) > spent ? le32(data + 12) - spent : 0;
    return true;
}

static void keep(uint64_t now) {
    unsigned char data[KEPT_BYTES] = {0};
    uint32_t seconds;
    gauge.kept_uah = gauge.charge_uah;
    gauge.kept_at = now;
    if (!rtc_read(&seconds)) return;
    memcpy(data, "SOBT", 4);
    put32(data + 4, 1);
    put32(data + 8, board_battery_cell->capacity_mah);
    put32(data + 12, (uint32_t)gauge.charge_uah);
    put32(data + 16, seconds);
    put32(data + 20, crc32_ieee(data, 20));
    (void)fs_settings_write(FS_SETTING_BATTERY, data, sizeof(data));
}

/* view still holds the previous reading. */
static void count(const struct battery_view *reading, uint64_t now) {
    const struct battery_cell *cell = board_battery_cell;
    int64_t millivolts = reading->millivolts, full = full_uah(), current;
    bool changed = reading->charger != view.charger || reading->charging != view.charging;
    if (!gauge.known) {
        gauge.known = changed = true;
        gauge.starting = !start_kept();
        gauge.start_until = now + START_US;
        gauge.at = gauge.kept_at = now;
        gauge.kept_uah = gauge.charge_uah;
    }
    uint64_t span = now - gauge.at;
    uint64_t asleep = gauge.standby_us < span ? gauge.standby_us : span;
    if (gauge.starting) {
        /* Standby inside the start (the screen turned off as it boots) took
         * its charge too: the highest reading counts from what is left. */
        gauge.charge_uah -= (int64_t)cell->standby_ma * 1000 * (int64_t)asleep / 3600000000;
        if (gauge.charge_uah < 0) gauge.charge_uah = 0;
        int32_t load_ma = reading->charging  ? -(int32_t)cell->charge_ma
                          : reading->charger ? 0
                                             : (int32_t)cell->light_ma;
        int64_t start =
            reading->charger && !reading->charging && millivolts >= cell->ocv[1]
                ? full
                : charge_at(millivolts + (int64_t)load_ma * cell->resistance_mohm / 1000);
        if (changed || (reading->charger ? start < gauge.charge_uah : start > gauge.charge_uah))
            gauge.charge_uah = start;
        current = (int64_t)load_ma * 1000;
        gauge.starting = now < gauge.start_until;
    } else {
        current = (ocv_at(gauge.charge_uah) - millivolts) * 1000000 / cell->resistance_mohm;
        if (current > DRAW_MAX_MA * 1000) current = DRAW_MAX_MA * 1000;
        if (current < -CHARGE_MAX_MA * 1000) current = -CHARGE_MAX_MA * 1000;
        gauge.charge_uah -= ((current + gauge.current_ua) / 2 * (int64_t)(span - asleep) +
                             (int64_t)cell->standby_ma * 1000 * (int64_t)asleep) /
                            3600000000;
        if (gauge.charge_uah < 0) gauge.charge_uah = 0;
        if (gauge.charge_uah > full) gauge.charge_uah = full;
        /* Charging that ended with the cell's voltage near full's: it is full. */
        if (reading->charger && view.charging && !reading->charging && millivolts >= cell->ocv[1])
            gauge.charge_uah = full;
    }
    gauge.current_ua = (int32_t)current;
    gauge.at = now;
    gauge.standby_us = 0;
}

/* The level shown for the counted charge: at once in the direction the
 * charger expects, a point at a time against it once two points off. */
static unsigned shown_level(bool charger) {
    int64_t full = full_uah();
    unsigned estimate = (unsigned)((gauge.charge_uah * 100 + full / 2) / full);
    unsigned shown = gauge.shown;
    if (!gauge.shown_set || gauge.starting || (charger ? estimate > shown : estimate < shown))
        shown = estimate;
    else if (charger ? estimate + 2 <= shown : estimate >= shown + 2)
        shown = charger ? shown - 1 : shown + 1;
    gauge.shown = shown;
    gauge.shown_set = true;
    return shown;
}

static void reset(void) { memset(&gauge, 0, sizeof(gauge)); }

static void standby_changed(bool active) {
    if (active) gauge.standby_since = time_us();
    else gauge.standby_us += time_us() - gauge.standby_since;
}

static void failed(bool given_up) { (void)given_up; }

static unsigned level_for(const struct battery_view *reading, uint64_t now) {
    count(reading, now);
    if (!gauge.starting && gauge.charge_uah != gauge.kept_uah && now - gauge.kept_at >= KEEP_US)
        keep(now);
    return shown_level(reading->charger);
}
#elif defined(board_battery_read)
/* A gauge's level steadied so that the icon does not jump: off a charger it
 * only falls and on one it only rises, and a step of 5% or more is taken
 * only once three readings in a row span at most two percentage points and a
 * minute or more from first to last; smaller steps in that direction are
 * taken at once, even after a brief wake. After boot, standby or three
 * failed reads, the same confirmation permits either direction: a charger
 * may have come and gone while not polling. */
enum { STEP = 5, AGREEING = 3, AGREE_SPREAD = 2, AGREE_US = 60000000 };

static uint64_t step_since;
static unsigned shown, step_readings, step_low, step_high;
static bool shown_valid, resync, step_charger;

static unsigned steady(unsigned percent, bool charger, uint64_t now) {
    if (!shown_valid) {
        shown_valid = resync = true;
        return percent;
    }
    bool toward = charger ? percent > shown : percent < shown;
    unsigned step = !toward ? 0 : charger ? percent - shown : shown - percent;
    /* A short wake still updates small steps in the expected direction.
     * Keep resync pending for any later correction needing confirmation. */
    if (step < STEP && (toward || !resync)) {
        step_readings = 0;
        return toward ? percent : shown;
    }
    unsigned low = step_readings && step_low < percent ? step_low : percent,
             high = step_readings && step_high > percent ? step_high : percent;
    if (!step_readings || charger != step_charger || high - low > AGREE_SPREAD) {
        step_since = now;
        step_readings = 1;
        step_low = step_high = percent;
        step_charger = charger;
    } else {
        step_low = low;
        step_high = high;
        if (step_readings < AGREEING) ++step_readings;
    }
    if (step_readings < AGREEING || now - step_since < AGREE_US) return shown;
    step_readings = 0;
    resync = false;
    return percent;
}

static void reset(void) {
    shown_valid = resync = false;
    step_readings = 0;
}

static void standby_changed(bool active) {
    step_readings = 0;
    if (!active) resync = true;
}

static void failed(bool given_up) {
    step_readings = 0;
    if (given_up) resync = true;
}

static unsigned level_for(const struct battery_view *reading, uint64_t now) {
    return shown = steady(reading->percent, reading->charger, now);
}
#endif

#ifdef board_battery_read
enum { FAILURES = 3 };

static unsigned failures;
#endif

void battery_init(void) {
    view = (struct battery_view){0};
    next_poll = 0;
    standby = false;
#ifdef board_battery_read
    failures = 0;
    reset();
#endif
}

/* Whether this board has a battery gauge (QEMU has none). */
static bool battery_supported(void) {
#ifdef board_battery_read
    return true;
#else
    return false; /* QEMU virt has no battery; never invent a percentage. */
#endif
}

const struct battery_view *battery_view(void) { return &view; }

void battery_standby(bool active) {
    if (active == standby || !battery_supported()) return;
    standby = active;
    next_poll = active ? UINT64_MAX : time_us();
#ifdef board_battery_read
    standby_changed(active);
#endif
}

bool battery_pending(void) { return battery_supported() && loop_time_us() >= next_poll; }

void battery_service(void *unused) {
    (void)unused;
    if (standby) return;
    uint64_t now = time_us();
    next_poll = now + POLL_US;
#ifdef board_battery_read
    struct battery_view reading;
    if (!board_battery_read(&reading)) {
        if (failures < FAILURES) ++failures;
        if (failures == FAILURES) view.available = false;
        failed(failures == FAILURES);
        return;
    }
    failures = 0;
    reading.percent = level_for(&reading, now);
    view = reading;
#endif
}
