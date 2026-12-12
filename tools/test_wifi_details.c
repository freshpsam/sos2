/* Exercise the Wi-Fi details UI with real profile serialization and a
 * synthetic connected radio. Never use the host's Wi-Fi or credentials. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "desktop_wifi.h"
#include "display.h"
#include "fs.h"
#include "page_host.h"
#include "remote_desktop.h"
#include "screen_keyboard.h"
#include "sha256.h"
#include "wifi_auth.h"
#include "wifi_setup.h"
#include "wire.h"

static unsigned char settings[188];
static struct wifi_radio_view radio;
static unsigned request, writes;
static uint32_t pixels[SCREEN_HEIGHT][USER_SURFACE_WIDTH_MIN];
static struct framebuffer fb = {.pixels = pixels, .width = USER_SURFACE_WIDTH_MIN,
                                .height = SCREEN_HEIGHT, .stride = sizeof(pixels[0])};
static char field[64], toggle[12], submit[12];
static unsigned field_y, toggle_x, submit_y, saved_y;

uint64_t time_us(void) { return 100; }
size_t entropy_read(void *out, size_t n) { (void)out; (void)n; return 0; }
bool fs_persistent_ready(void) { return true; }
bool fs_session_only(void) { return false; }
int32_t fs_settings_read(enum fs_setting key, void *out, unsigned capacity) {
    assert(key == FS_SETTING_WIFI && capacity == sizeof(settings));
    memcpy(out, settings, sizeof(settings));
    return sizeof(settings);
}
int32_t fs_settings_write(enum fs_setting key, const void *data, unsigned n) {
    assert(key == FS_SETTING_WIFI && n == sizeof(settings));
    memcpy(settings, data, n);
    ++writes;
    return 0;
}

bool remote_desktop_on(void) { return false; }
bool remote_desktop_set(bool on) { return !on; }
const char *remote_desktop_password(void) { return ""; }
void haptics_tap(void) {}
char screen_keyboard_text(const struct user_event *event) { (void)event; return 0; }
char *decimal(char *s, unsigned n) { return s + sprintf(s, "%u", n); }
void page_host_redraw(void) {}
void page_host_redraw_region(unsigned x, unsigned y, unsigned width, unsigned height,
                             void (*paint)(struct framebuffer *, unsigned, unsigned)) {
    (void)width; (void)height;
    paint(&fb, x, y);
}
unsigned page_host_surface_width(void) { return fb.width; }
unsigned page_host_card_columns(void) { return 1; }
unsigned page_host_card_width(void) { return fb.width - 2 * DESKTOP_MARGIN; }
unsigned page_host_card_x(unsigned column) { (void)column; return DESKTOP_MARGIN; }
int page_host_card_at(unsigned x, unsigned y, unsigned top) {
    (void)x; (void)y; (void)top;
    return -1;
}
void page_host_card(struct framebuffer *s, unsigned x, unsigned y, unsigned width,
                    const char *name, const char *mode, bool dim) {
    (void)s; (void)x; (void)width; (void)name; (void)mode; (void)dim;
    saved_y = y;
}
void page_host_text_field(struct framebuffer *s, unsigned x, unsigned y, unsigned width,
                          const char *value, bool selected, int cursor) {
    (void)s; (void)x; (void)width; (void)selected; (void)cursor;
    field_y = y;
    assert(strlen(value) < sizeof(field));
    strcpy(field, value);
}
void page_host_button(struct framebuffer *s, unsigned x, unsigned y, unsigned width,
                      const char *text, bool marked) {
    (void)s; (void)width; (void)marked;
    if (field_y && y == field_y) {
        toggle_x = x;
        assert(strlen(text) < sizeof(toggle));
        strcpy(toggle, text);
    } else if (!strcmp(text, "FORGET") || !strcmp(text, "CONNECT")) {
        submit_y = y;
        strcpy(submit, text);
    }
}

static bool start(const unsigned char *mac) { return wifi_mac_valid(mac); }
static bool pending(void) { return false; }
static void service(void *context) { (void)context; }
static void snapshot(struct wifi_radio_view *v) { *v = radio; }
static void scan(void) {}
static unsigned join(const struct wifi_profile *profile) {
    assert(profile);
    radio.state = WIFI_RADIO_CONNECTED;
    radio.request_id = ++request;
    radio.current.modes = 1u << profile->security;
    radio.current.ssid_length = profile->ssid_length;
    memcpy(radio.current.ssid, profile->ssid, profile->ssid_length);
    return request;
}

static void tap(unsigned x, unsigned y) {
    struct pointer_event e = {.x = x + 2, .y = y + 2, .down = true};
    desktop_wifi_pointer(&e, true, false);
    e.down = false;
    desktop_wifi_pointer(&e, false, true);
    desktop_wifi_render(&fb);
}

static void reopen(void) {
    static const struct wifi_setup_ops ops = {
        start, pending, service, snapshot, scan, join, wifi_auth_credential};
    desktop_wifi_close();
    wifi_setup_init(&ops, NULL);
    wifi_setup_service(NULL);
    desktop_wifi_open();
    desktop_wifi_render(&fb);
    assert(saved_y);
    tap(DESKTOP_MARGIN, saved_y);
    assert(toggle_x && field_y && submit_y);
}

int main(void) {
    const char text[] = "Test Only!";
    struct wifi_profile profile = {.mac = {2,0,0,0,0,1}, .security = WIFI_WPA2_PSK,
                                   .ssid = "TEST", .ssid_length = 4, .pmk = {1}};
    memcpy(settings, "SOWS", 4);
    put32(settings + 4, 1);
    put32(settings + 8, 1);
    memcpy(settings + 16, profile.mac, 6);
    assert(wifi_profile_write(&profile, settings + 24));
    put32(settings + 184, crc32_ieee(settings, 184));
    reopen();
    assert(!strcmp(field, "Not stored") && !strcmp(toggle, "EDIT") && !strcmp(submit, "FORGET"));
    tap(toggle_x, field_y);
    assert(desktop_wifi_editing() && !field[0] && !writes && request == 1);
    for (const char *c = text; *c; ++c)
        desktop_wifi_key(&(struct user_event){.flags = USER_EVENT_DOWN}, *c);
    desktop_wifi_render(&fb);
    assert(!strcmp(field, "**********") && !strcmp(toggle, "SHOW") && !strcmp(submit, "CONNECT"));
    tap(toggle_x, field_y);
    assert(!strcmp(field, text) && !strcmp(toggle, "HIDE"));
    tap(toggle_x, field_y);
    assert(!strcmp(field, "**********") && !writes && request == 1);
    tap(DESKTOP_MARGIN, submit_y);
    wifi_setup_service(NULL);
    assert(writes == 1 && request == 2);
    reopen();
    assert(!strcmp(field, "**********") && !strcmp(toggle, "SHOW") && !strcmp(submit, "FORGET"));
    tap(toggle_x, field_y);
    assert(!strcmp(field, text) && !strcmp(toggle, "HIDE"));
    reopen();
    assert(!strcmp(field, "**********") && !strcmp(toggle, "SHOW") && writes == 1);
    puts("Wi-Fi details passed: key-only, edit, show/hide, save, reload and remask");
}
