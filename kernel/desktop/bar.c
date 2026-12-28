#include "panels.h"
#include "apps.h"
#include "audio/audio.h"
#include "battery.h"
#include "display.h"
#include "page.h"
#include "platform.h"
#include "process/process.h"
#include "system/clock.h"
#include "widgets.h"

enum {
    HEADER_Y = (SURFACE_TOP - CONTROL_HEIGHT) / 2,
    CLOSE_X = DESKTOP_MARGIN,
    HOME_X = CLOSE_X + BUTTON_PITCH
};

/* The header's right end: stacked CPU/RAM percentages and stacked UTC date
 * and time on shared scale-1 baselines, followed by the battery (44x22,
 * replaced by the volume bar while volume changes). */
enum {
    TITLE_Y = (SURFACE_TOP - DESKTOP_TEXT_HEIGHT) / 2,
    STACK_H = 2 * DESKTOP_SMALL_HEIGHT + DESKTOP_GAP,
    STACK_TOP = (SURFACE_TOP - STACK_H) / 2,
    STACK_BOTTOM = STACK_TOP + DESKTOP_SMALL_HEIGHT + DESKTOP_GAP,
    STATS_W = 8 * 6 - 1, /* "CPU 100%" / "RAM 100%" */
    STATS_VALUE_X = 4 * 6,
    CLOCK_X = STATS_W + DESKTOP_GAP,
    CLOCK_W = 10 * 6 - 1, /* "YYYY-MM-DD" / "HH:MM UTC" */
    BATTERY_W = 44,
    BATTERY_H = 22,
    BATTERY_X = CLOCK_X + CLOCK_W + DESKTOP_SPACE,
    BATTERY_Y = (SURFACE_TOP - BATTERY_H) / 2,
    BATTERY_TIP = 3,
    VOLUME_W = BATTERY_W + BATTERY_TIP,
    VOLUME_H = DESKTOP_TEXT_HEIGHT,
    VOLUME_Y = (SURFACE_TOP - VOLUME_H) / 2,
    STATUS_WIDTH = BATTERY_X + VOLUME_W + DESKTOP_MARGIN
};

enum {
    STATUS_PERIOD_US = 100000,
    MONITOR_PERIOD_US = 1000000,
    VOLUME_SHOWN_US = 2000000,
    NOTICE_SHOWN_US = 5000000
};

/* What the top bar's status block shows: the clock's minute (UINT64_MAX: not
 * set), the battery, and the CPUs' and the RAM's use in percent. */
static struct status {
    uint64_t minute;
    struct battery_view battery;
    unsigned cpu, ram;
    bool ram_low;
} status = {.minute = UINT64_MAX};

/* When CPU and RAM were last sampled (0: not since the screen came on), and
 * the programs' CPU time by then. */
static uint64_t monitor_at, monitor_user_us;
/* When desktop_bar_tick next reads the clock and the battery: the clock shows
 * minutes, and both change slowly, so not every turn (that read the timer and
 * divided its time by 60 s in 64 bits). CPU and RAM sample once a second. */
static uint64_t status_next;

/* The volume is shown until then (0: the battery is). */
static uint64_t volume_until;

/* The notice in the top bar, while until is not 0: a page's
 * SYS_BROWSER(USER_BROWSER_NOTICE) (green; a tap opens the page, slot) or,
 * with slot UINT32_MAX, a system or desktop error (red; a tap dismisses it).
 * until is UINT64_MAX before the first frame is shown and while the screen
 * is off: its 5 s start once the desktop is actually on screen, so that
 * what failed in standby can still be read after it. */
static struct {
    char text[USER_BROWSER_TITLE_MAX + 1];
    unsigned slot;
    uint64_t until;
} notice;

static bool error_shown(void) { return notice.until && notice.slot == UINT32_MAX; }

static bool on_screen(void) { return desktop.presented && page_host_screen_on(); }

static unsigned status_left(void) { return page_host_surface_width() - STATUS_WIDTH; }

static unsigned title_right(void) { return status_left() - DESKTOP_SPACE; }

/* The first of the desktop's three buttons: where Home is over a page, or
 * further left when the status block leaves less room. */
static unsigned wifi_x(void) {
    unsigned x = title_right() - 3 * BUTTON_PITCH + DESKTOP_GAP;
    return x < HOME_X ? x : HOME_X;
}

/* The top bar's place between the buttons and the status block: a transient
 * notice while it lasts (green for a page, red for an error); else over a
 * page its title, else its address, or the app's name. */
static unsigned title_left(void) {
    unsigned last = desktop.panel == PANEL_DESKTOP ? wifi_x() + 2 * BUTTON_PITCH : HOME_X;
    return last + BUTTON_WIDTH + DESKTOP_SPACE;
}

static bool notice_overlays_header(void) {
    if (desktop.panel != PANEL_DESKTOP || !error_shown()) return false;
    unsigned left = title_left(), right = title_right();
    return right <= left || (unsigned)gfx_text_width(notice.text, 1) > right - left;
}

static unsigned notice_left(void) {
    return notice_overlays_header() ? DESKTOP_MARGIN : title_left();
}

int desktop_bar_hit(unsigned x, unsigned y) {
    if (notice.until && y < SURFACE_TOP && x >= notice_left() && x < title_right())
        return BAR_NOTICE;
    if (y < HEADER_Y || y >= HEADER_Y + CONTROL_HEIGHT) return -1;
    if (desktop.panel == PANEL_DESKTOP) {
        if (notice_overlays_header()) return -1;
        for (int i = 0; i < 3; ++i)
            if (in_button(x, wifi_x() + i * BUTTON_PITCH)) return BAR_WIFI + i;
        return -1;
    }
    if (!desktop.panel && in_button(x, CLOSE_X)) return BAR_CLOSE;
    return in_button(x, HOME_X) ? BAR_HOME : -1;
}

static void header_button(struct framebuffer *screen, unsigned x, const char *text, bool active) {
    widget_button(screen, x, HEADER_Y, BUTTON_WIDTH, text, active);
}

static void title_render(struct framebuffer *screen) {
    unsigned left = notice.until ? notice_left() : title_left(), right = title_right();
    const struct page *p = front();
    if (right <= left) return;
    gfx_rect(screen, (int)left, 0, (int)(right - left), SURFACE_TOP, DESKTOP_BACKGROUND);
    if (notice.until) {
        unsigned scale = desktop.panel == PANEL_DESKTOP ||
                                 (unsigned)gfx_text_width(notice.text, DESKTOP_SCALE) > right - left
                             ? 1
                             : DESKTOP_SCALE;
        gfx_text_within(screen, left, (SURFACE_TOP - DESKTOP_SMALL_HEIGHT * scale) / 2, notice.text,
                        scale, error_shown() ? DESKTOP_WARNING : DESKTOP_ACCENT, right - left);
    } else if (p)
        gfx_text_within(screen, left, TITLE_Y, page_name(p), DESKTOP_SCALE, DESKTOP_MUTED,
                        right - left);
}

static void page_header_render(struct framebuffer *screen) {
    gfx_rect(screen, 0, 0, (int)status_left(), SURFACE_TOP, DESKTOP_BACKGROUND);
    if (!notice_overlays_header()) {
        unsigned next = desktop.panel == PANEL_DESKTOP ? wifi_x() : HOME_X;
        if (!desktop.panel) header_button(screen, CLOSE_X, "CLOSE", false);
        else desktop_label(screen, CLOSE_X, 0, next - DESKTOP_GAP - CLOSE_X, SURFACE_TOP, "SOS2",
                           DESKTOP_SCALE, DESKTOP_TEXT);
        if (desktop.panel == PANEL_DESKTOP) {
            header_button(screen, next, "WI-FI", false);
            header_button(screen, next + BUTTON_PITCH, "REMOTE", false);
            header_button(screen, next + 2 * BUTTON_PITCH, "UPDATE", page_of(apps_update()) != 0);
        } else header_button(screen, next, "HOME", false);
    }
    title_render(screen);
}

static void stat_render(struct framebuffer *screen, int y, const char *name, unsigned percent,
                        bool warning) {
    int x = (int)status_left();
    char text[5];
    stpcpy(decimal(text, percent), "%");
    gfx_text(screen, x, y, name, 1, DESKTOP_MUTED);
    gfx_text(screen, x + STATS_VALUE_X, y, text, 1,
             warning || percent >= 90 ? DESKTOP_WARNING : DESKTOP_TEXT);
}

/* UTC calendar date from Unix days (1970-01-01 = 0), civil_from_days. */
static void utc_date(uint64_t days, unsigned *year, unsigned *month, unsigned *day) {
    uint64_t z = days + 719468;
    uint64_t era = z / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    uint64_t y = (uint64_t)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    *day = doy - (153 * mp + 2) / 5 + 1;
    *month = mp < 10 ? mp + 3 : mp - 9;
    *year = (unsigned)(y + (*month <= 2));
}

static void put_digits(char *out, unsigned count, unsigned value) {
    for (; count--; value /= 10) out[count] = (char)('0' + value % 10);
}

static void clock_render(struct framebuffer *screen) {
    int left = (int)(status_left() + CLOCK_X);
    char date[11] = "---- -- --";
    char time[6] = "--:--";
    if (status.minute != UINT64_MAX) {
        unsigned year, month, day;
        utc_date(status.minute / 1440, &year, &month, &day);
        put_digits(date, 4, year);
        put_digits(date + 5, 2, month);
        put_digits(date + 8, 2, day);
        date[4] = date[7] = '-';
        put_digits(time, 2, (unsigned)(status.minute / 60 % 24));
        put_digits(time + 3, 2, (unsigned)(status.minute % 60));
    }
    gfx_text(screen, left, STACK_TOP, date, 1, DESKTOP_MUTED);
    gfx_text(screen, left, STACK_BOTTOM, time, 1, DESKTOP_TEXT);
    gfx_text(screen, left + 6 * 6, STACK_BOTTOM, "UTC", 1, DESKTOP_MUTED);
}

/* A bar, filled to the level, in the battery's place: white for the
 * speakers, green for headphones. */
static void volume_render(struct framebuffer *screen) {
    unsigned color = audio_headphones() ? DESKTOP_ACCENT : DESKTOP_TEXT, level = audio_volume();
    int x = (int)(status_left() + BATTERY_X);
    gfx_rect(screen, x, VOLUME_Y, VOLUME_W, VOLUME_H, color);
    gfx_rect(screen, x + 2, VOLUME_Y + 2, VOLUME_W - 4, VOLUME_H - 4, DESKTOP_BACKGROUND);
    if (level)
        gfx_rect(screen, x + 3, VOLUME_Y + 3, (VOLUME_W - 6) * level / AUDIO_VOLUME_STEPS,
                 VOLUME_H - 6, color);
}

/* The outline is green on a charger and red at 15 % or less. While the
 * battery charges, a plus on its level bar; otherwise the percentage, in
 * white at the buttons' size over the level bar in a darker shade of the
 * outline, so the digits read on the bar and beside it alike. Without a
 * gauge, an empty outline. */
static void battery_render(struct framebuffer *screen) {
    const struct battery_view *b = &status.battery;
    bool low = b->percent <= 15;
    unsigned color = !b->available ? DESKTOP_MUTED : b->charger ? DESKTOP_ACCENT
                     : low ? DESKTOP_WARNING : DESKTOP_TEXT;
    const int left = (int)(status_left() + BATTERY_X);
    gfx_rect(screen, left, BATTERY_Y, BATTERY_W, BATTERY_H, color);
    gfx_rect(screen, left + 2, BATTERY_Y + 2, BATTERY_W - 4, BATTERY_H - 4, DESKTOP_BACKGROUND);
    gfx_rect(screen, left + BATTERY_W, BATTERY_Y + 7, BATTERY_TIP, BATTERY_H - 14, color);
    if (!b->available) return;
    int bar = (int)((BATTERY_W - 6) * b->percent / 100);
    if (b->charging) {
        gfx_rect(screen, left + 3, BATTERY_Y + 3, bar, BATTERY_H - 6, color);
        int x = left + BATTERY_W / 2, y = BATTERY_Y + BATTERY_H / 2;
        gfx_rect(screen, x - 2, y - 6, 4, 12, DESKTOP_BACKGROUND);
        gfx_rect(screen, x - 6, y - 2, 12, 4, DESKTOP_BACKGROUND);
        gfx_rect(screen, x - 1, y - 5, 2, 10, color);
        gfx_rect(screen, x - 5, y - 1, 10, 2, color);
        return;
    }
    gfx_rect(screen, left + 3, BATTERY_Y + 3, bar, BATTERY_H - 6,
             b->charger ? 0x1f5c4e
             : low      ? 0x73302a
                        : DESKTOP_BUTTON);
    char digits[12];
    decimal(digits, b->percent);
    desktop_label(screen, left, BATTERY_Y, BATTERY_W, BATTERY_H, digits, DESKTOP_SCALE,
                  DESKTOP_TEXT);
}

static void status_render(struct framebuffer *screen) {
    gfx_rect(screen, (int)status_left(), 0, STATUS_WIDTH, SURFACE_TOP, DESKTOP_BACKGROUND);
    stat_render(screen, STACK_TOP, "CPU", status.cpu, false);
    stat_render(screen, STACK_BOTTOM, "RAM", status.ram, status.ram_low);
    clock_render(screen);
    if (volume_until) volume_render(screen);
    else battery_render(screen);
}

void desktop_bar_render(struct framebuffer *screen) {
    page_header_render(screen);
    status_render(screen);
}

void desktop_bar_title_changed(void) {
    if (title_right() > title_left())
        page_host_redraw_region(title_left(), 0, title_right() - title_left(), SURFACE_TOP,
                                title_render);
}

static void notice_changed(void) {
    if (desktop.panel == PANEL_DESKTOP)
        page_host_redraw_region(0, 0, status_left(), SURFACE_TOP, page_header_render);
    else desktop_bar_title_changed();
}

static void show_notice(const char *text, size_t length, unsigned slot) {
    if (!length) return;
    if (length > USER_BROWSER_TITLE_MAX) length = USER_BROWSER_TITLE_MAX;
    memcpy(notice.text, text, length);
    notice.text[length] = 0;
    blank_controls(notice.text);
    notice.slot = slot;
    notice.until = on_screen() ? time_us() + NOTICE_SHOWN_US : UINT64_MAX;
    notice_changed();
}

bool desktop_bar_drop(unsigned slot) {
    if (!notice.until || notice.slot != slot) return false;
    notice.until = 0;
    return true;
}

void desktop_bar_error(const char *text) {
    if (text) show_notice(text, strlen(text), UINT32_MAX);
    else if (desktop_bar_drop(UINT32_MAX)) notice_changed();
}

int32_t desktop_bar_browser_notice(unsigned slot, const char *text, size_t length) {
    struct page *p = page(slot);
    if (!p) return USER_ENODEV;
    if (!length || length > USER_BROWSER_TITLE_MAX) return USER_EINVAL;
    if (error_shown() || (notice.until && notice.slot != slot && p != desktop.selected))
        return USER_EBUSY;
    show_notice(text, length, slot);
    return 0;
}

void desktop_bar_device_error(enum bar_device device, const char *error) {
    static const char *const failure[BAR_DEVICES] = {
        [BAR_DEVICE_STORAGE] = "PERSISTENT STORAGE UNAVAILABLE",
        [BAR_DEVICE_RANDOM] = "SECURE RANDOMNESS UNAVAILABLE: ",
        [BAR_DEVICE_TOUCH] = "TOUCH UNAVAILABLE: ",
        [BAR_DEVICE_USB_LINK] = "USB UNAVAILABLE: ",
        [BAR_DEVICE_USB] = "USB DEVICE FAILED: "};
    static char shown[BAR_DEVICES][73];
    char text[sizeof(shown[0])] = "";
    if (error) {
        char *end = stpcpy(text, failure[device]);
        while (*error && end < text + sizeof(text) - 1) *end++ = *error++;
    }
    if (!strcmp(text, shown[device])) return;
    memcpy(shown[device], text, sizeof(text));
    desktop_bar_error(text);
}

void desktop_bar_action(int action) {
    if (action == BAR_UPDATE) page_host_open_app(apps_update(), "UPDATE");
    else if (action == BAR_WIFI) page_host_show(desktop.selected, PANEL_WIFI);
    else if (action == BAR_REMOTE) page_host_show(desktop.selected, PANEL_REMOTE);
    else if (action == BAR_HOME) page_host_home();
    else if (action == BAR_NOTICE) {
        notice.until = 0;
        if (!page_host_select(page(notice.slot))) notice_changed();
    } else if (action == BAR_CLOSE && front()) process_close(desktop.selected->slot);
}

void desktop_bar_tick(void) {
    uint64_t now = loop_time_us();
    if (volume_until && now >= volume_until) {
        volume_until = 0;
        page_host_redraw_region(status_left(), 0, STATUS_WIDTH, SURFACE_TOP, status_render);
    }
    if (notice.until == UINT64_MAX && on_screen()) notice.until = now + NOTICE_SHOWN_US;
    if (notice.until && now >= notice.until) {
        notice.until = 0;
        notice_changed();
    }
    if (now < status_next) return;
    status_next = now + STATUS_PERIOD_US;
    struct status s = status;
    uint64_t us;
    s.minute = system_clock_read(&us) ? us / 60000000 : UINT64_MAX;
    s.battery = *battery_view();
    if (s.battery.percent > 100) s.battery.available = false;
    if (!monitor_at || now >= monitor_at + MONITOR_PERIOD_US) {
        uint64_t user_us = process_cpu_us(), busy = monitor_at ? user_us - monitor_user_us : 0;
        uint64_t capacity = (now - monitor_at) * process_cpu_count();
        s.cpu = busy < capacity ? (unsigned)((busy * 100 + capacity / 2) / capacity) : 100;
        uint64_t total = pages_total(), used = total - pages_available();
        s.ram = total ? (unsigned)((used * 100 + total / 2) / total) : 0;
        s.ram_low = total && total - used < PAGES_SHORT;
        monitor_at = now;
        monitor_user_us = user_us;
    }
    if (!memcmp(&s, &status, sizeof(s))) return;
    status = s;
    page_host_redraw_region(status_left(), 0, STATUS_WIDTH, SURFACE_TOP, status_render);
}

void desktop_bar_wake(void) { monitor_at = status_next = 0; }

void desktop_bar_volume(int step) {
    audio_volume_step(step);
    volume_until = time_us() + VOLUME_SHOWN_US;
    page_host_redraw_region(status_left(), 0, STATUS_WIDTH, SURFACE_TOP, status_render);
}

void desktop_bar_clock_status(void) {
    status_next = 0;
    desktop_bar_tick();
}
