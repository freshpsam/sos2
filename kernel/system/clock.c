#include "clock.h"
#include "storage/fs.h"
#include "desktop/page_host.h"
#include "machine.h"
#include "sha256.h"
#include "platform.h"

#define POLL_US         5000000ull
#define CHECKPOINT_US   300000000ull
#define MAX_AGE_SECONDS 315576000u

/* The wall time when the RTC counted reference, as FS_SETTING_CLOCK keeps
 * it; floor: the RTC's last saved count, below which it was reset. */
struct calibration {
    char magic[4];
    uint32_t version, kind, valid, reference, floor;
    uint64_t epoch_us;
    uint32_t zero, crc;
};
_Static_assert(sizeof(struct calibration) == 40, "the saved record");
static struct calibration calibration;
static uint64_t wall_base, monotonic_base, last_sample, next_poll, next_checkpoint;
static uint64_t requested_us, requested_at;
static uint32_t last_counter;
static bool ready, storage, tracking, have_record, working, requested;
/* Any CPU reads the time (system_clock_read) while CPU 0 keeps it: odd
 * while apply or invalidate changes what a reader takes. */
static uint32_t sequence;

/* Howard Hinnant's days_from_civil. */
bool unix_time(unsigned year, unsigned month, unsigned day, unsigned hour, unsigned minute,
               unsigned second, uint32_t *seconds) {
    if (!year || !day || !month || month > 12 || hour > 23 || minute > 59 || second > 59)
        return false;
    year -= month <= 2;
    unsigned of_era = year % 400, of_year = (153 * ((month + 9) % 12) + 2) / 5 + day - 1;
    of_year += of_era * 365 + of_era / 4 - of_era / 100;
    int64_t total = (year / 400 * 146097ll + of_year - 719468) * 86400 + hour * 3600 +
                    minute * 60 + second;
    if (total < 0 || total > UINT32_MAX) return false;
    *seconds = (uint32_t)total;
    return true;
}

static void change(void) {
    arch_memory_barrier();
    __atomic_store_n(&sequence, sequence + 1, __ATOMIC_RELAXED);
    arch_memory_barrier();
}

static bool in_range(uint64_t us) {
    return us >= SYSTEM_CLOCK_MIN_SECONDS * 1000000 && us < SYSTEM_CLOCK_END_SECONDS * 1000000;
}

static bool saved_valid(const struct calibration *c) {
    return !memcmp(c->magic, "SOTC", 4) && c->version == 1 && c->kind == rtc_kind() &&
           c->valid <= 1 && !c->zero && c->floor >= c->reference && in_range(c->epoch_us) &&
           c->crc == crc32_ieee(c, offsetof(struct calibration, crc));
}

static bool persist(struct calibration value) {
    memcpy(value.magic, "SOTC", 4);
    value.version = 1;
    value.kind = rtc_kind();
    value.crc = crc32_ieee(&value, offsetof(struct calibration, crc));
    return !fs_settings_write(FS_SETTING_CLOCK, &value, sizeof(value));
}

static void calibrate(uint32_t counter, uint64_t us) {
    calibration = (struct calibration){
        .valid = true, .reference = counter, .floor = counter, .epoch_us = us};
}

/* How far the RTC has counted, saved. */
static bool checkpoint(uint32_t counter) {
    struct calibration next = calibration;
    next.floor = counter;
    if (!persist(next)) return false;
    calibration = next;
    return true;
}

static bool restored_time(uint32_t counter, uint64_t *us) {
    uint32_t seconds = counter - calibration.reference;
    if (!calibration.valid || counter < calibration.floor || seconds > MAX_AGE_SECONDS)
        return false;
    *us = calibration.epoch_us + (uint64_t)seconds * 1000000;
    return in_range(*us);
}

static void apply(uint64_t us, uint64_t sample, uint32_t counter, bool monitor) {
    change();
    wall_base = us;
    monotonic_base = last_sample = sample;
    ready = true;
    change();
    last_counter = counter;
    next_poll = time_us() + POLL_US;
    next_checkpoint = time_us() + CHECKPOINT_US;
    tracking = monitor;
}

static void invalidate(void) {
    change();
    ready = tracking = false;
    change();
    desktop_bar_clock_status();
    /* Persist invalidation so the RTC's assumed Unix epoch does not silently
     * restore time after a reset or frozen counter. */
    if (storage) {
        calibration.valid = false;
        if (persist(calibration)) have_record = true;
    }
}

void system_clock_init(void) {
    storage = fs_persistent_ready();
    struct calibration saved;
    int size = fs_settings_read(FS_SETTING_CLOCK, &saved, sizeof(saved));
    if (size != USER_ENOENT && size != USER_ENODEV) {
        if (size != (int)sizeof(saved) || !saved_valid(&saved)) goto done;
        calibration = saved;
        have_record = true;
        if (!calibration.valid) goto done;
    }
    uint32_t counter = 0;
    if (!rtc_read(&counter)) {
        if (have_record) invalidate();
        goto done;
    }
    uint64_t sample = time_us(), us = 0;
    if (!have_record) {
        if (rtc_kind() != RTC_UNIX || !in_range((uint64_t)counter * 1000000)) goto done;
        calibrate(counter, (uint64_t)counter * 1000000);
    }
    if (!restored_time(counter, &us)) {
        if (have_record) invalidate();
        goto done;
    }
    apply(us, sample, counter, true);
    if (storage && have_record) (void)checkpoint(counter);
done:
    /* The header's clock shows the time once it is known. */
    desktop_bar_clock_status();
}

bool system_clock_ready(void) { return ready; }

bool system_clock_read(uint64_t *us) {
    if (!us) return false;
    uint64_t wall, monotonic;
    bool known;
    for (;;) {
        uint32_t before = __atomic_load_n(&sequence, __ATOMIC_RELAXED);
        arch_memory_barrier();
        known = ready;
        wall = wall_base;
        monotonic = monotonic_base;
        arch_memory_barrier();
        if (!(before & 1) && __atomic_load_n(&sequence, __ATOMIC_RELAXED) == before) break;
        arch_yield();
    }
    uint64_t now = time_us();
    if (!known || now < monotonic ||
        now - monotonic >= SYSTEM_CLOCK_END_SECONDS * 1000000 - wall)
        return false;
    *us = wall + (now - monotonic);
    return true;
}

bool system_clock_synchronize(uint64_t us) {
    if (!in_range(us) || working || requested) return false;
    requested_us = us;
    requested_at = time_us();
    requested = true;
    return true;
}

bool system_clock_pending(void) { return requested || (tracking && loop_time_us() >= next_poll); }

void system_clock_service(void) {
    if (!system_clock_pending()) return;
    working = true;
    storage = fs_persistent_ready();
    if (requested) {
        requested = false;
        uint32_t counter = 0;
        bool rtc_available = rtc_read(&counter);
        uint64_t sample = time_us(), us = requested_us + (sample - requested_at);
        if (sample >= requested_at && in_range(us)) {
            /* A missing/failing disk or RTC must not prevent a RAM boot from
             * getting useful time. Keep all filesystem work on this worker. */
            calibrate(counter, us);
            have_record = storage && rtc_available && persist(calibration);
            apply(us, sample, counter, rtc_available);
            desktop_bar_clock_status();
        }
    } else {
        uint32_t counter = 0;
        bool rtc_available = rtc_read(&counter);
        uint64_t sample = time_us();
        next_poll = sample + POLL_US;
        uint64_t elapsed = sample - last_sample,
                 advance =
                     counter >= last_counter ? (uint64_t)(counter - last_counter) * 1000000 : 0;
        uint64_t difference = elapsed > advance ? elapsed - advance : advance - elapsed, us;
        if (!rtc_available || counter < last_counter || sample < last_sample ||
            difference > 2000000 || !restored_time(counter, &us))
            invalidate();
        else {
            last_counter = counter;
            last_sample = sample;
            if (have_record && storage && sample >= next_checkpoint)
                next_checkpoint = sample + (checkpoint(counter) ? CHECKPOINT_US : 60000000);
        }
    }
    working = false;
}
