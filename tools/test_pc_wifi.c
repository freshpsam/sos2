/* Host test for the x64 radio and the real station, with a USB register
 * model and a scripted open AP. No radio, credentials or disk required. */
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "pc.h"
#include "runtime_files.h"
#include "wifi_ccmp.h"
#include "wifi_device.h"
#include "wifi_setup.h"
#include "wire.h"

static struct wifi_setup_ops ops;
static uint64_t clock_us;
static uint8_t regs[65536], *posted;
static unsigned entries, pending, sent, received, last_fc;

void wifi_setup_init(const struct wifi_setup_ops *o, const struct wifi_profile *p) {
    assert(!p);
    ops = *o;
}
const struct wifi_setup_view *wifi_setup_view(void) {
    static struct wifi_setup_view view;
    return &view;
}
const struct runtime_file *runtime_file_find(const char *path) { (void)path; return NULL; }
const void *runtime_file_data(const struct runtime_file *file) { (void)file; return NULL; }
bool network_startup_pending(void) { return false; }
bool entropy_available(void) { return false; }
size_t entropy_read(void *out, size_t n) { (void)out; (void)n; return 0; }
void kernel_io_wait(void) { clock_us += 1000; }
uint64_t time_us(void) { return clock_us; }
uint64_t loop_time_us(void) { return clock_us; }
void delay_us(uint64_t us) { clock_us += us; }
_Noreturn void panic(const char *message) { puts(message); abort(); }
void pc_log(const char *fmt, ...) { (void)fmt; }

bool usb_control(unsigned slot, uint8_t type, uint8_t request, uint16_t reg, uint16_t index,
                 void *data, uint16_t size, uint32_t timeout) {
    assert(slot == 1 && request == 5 && index == 0 && timeout && reg + size <= 65536);
    if (type == 0xc0) memcpy(data, regs + reg, size);
    else {
        assert(type == 0x40);
        memcpy(regs + reg, data, size);
        if (reg == 0x30) {
            static const uint8_t efuse[] = {0x0e, 0x29, 0x81, 0xff};
            unsigned at = (le32(data) >> 8) & 1023;
            assert(at < sizeof(efuse));
            put32(regs + reg, 0x80000000 | efuse[at]);
        }
        if (reg == 5) regs[5] &= ~1;
        if (reg == 0x1e0) {
            ++entries;
            put32(regs + reg, 0);
        }
        if (reg == 0xc90 && le32(data) >> 20 == 0x18) {
            put32(regs + 0xd04, le32(data) & 0xfffff);
            put32(regs + 0xd08, le32(data) & 0xfffff);
        }
    }
    return true;
}

bool usb_receive_start(const struct usb_endpoint *e, void *data, uint32_t size) {
    assert(!posted && e->dci == 9 && size >= 512);
    posted = data;
    return true;
}

int usb_receive_poll(const struct usb_endpoint *e, uint32_t size, uint32_t *done) {
    assert(posted && e->dci == 9 && pending <= size);
    if (!pending) return 0;
    *done = pending;
    pending = 0;
    posted = NULL;
    return 1;
}

bool usb_bulk(const struct usb_endpoint *e, void *data, uint32_t size, uint32_t *done,
              uint32_t timeout) {
    const uint8_t *p = data;
    assert(e->dci == 10 && timeout && size % 512 && p[2] == 40);
    unsigned offset = p[2] + p[7] * 8;
    assert(offset + le16(p) == size);
    unsigned check = 0;
    for (unsigned i = 0; i < 32; i += 2) check ^= le16(p + i);
    assert(!check);
    last_fc = le16(p + offset);
    ++sent;
    *done = size;
    return true;
}

static void tick(void) {
    clock_us += 10000;
    ops.service(NULL);
    assert(!wifi_device_view()->failed);
}

static void inject(const uint8_t *packet, unsigned length, unsigned flags) {
    assert(posted && !pending);
    memset(posted, 0, 56);
    put32(posted, length | (4 << 16) | flags);
    memcpy(posted + 56, packet, length);
    pending = length + 56;
    tick();
}

static void ethernet(const void *frame, unsigned length) {
    assert(length == 15 && ((const uint8_t *)frame)[14] == 42);
    ++received;
}

static void ccmp(void) {
    /* AESCCM(key=00..0f, tag_length=8), nonce 00 || A2 || 000000000001,
     * AAD FC || A1 || A2 || A3 || 0000. Independent Python cryptography result. */
    static const uint8_t expected[] = {
        1, 0, 0, 0x20, 0, 0, 0, 0, 0xbb, 0x59, 0x5d, 0xa3, 0x84, 0x4e, 0x0e, 0xcf,
        0x83, 0x01, 0xa0, 0xc8, 0x25, 0x07, 0x5a, 0x3a, 0x5c, 0x48, 0xf4};
    uint8_t f[35] = {8, 0x42, 0, 0, 2,0,0,0,0,1, 2,0,0,0,0,2, 2,0,0,0,0,3, 0x70};
    memcpy(f + 24, "test frame!", 11);
    struct wifi_ccmp keys = {0};
    struct wifi_key key = {.type = WIFI_KEY_PAIRWISE};
    struct wifi_rx_status rx = {0};
    for (unsigned i = 0; i < 16; ++i) key.key[i] = i;
    uint8_t sealed[80], plain[80];
    assert(wifi_ccmp_install(&keys, &key));
    unsigned n = wifi_ccmp_seal(&keys, f, sizeof(f), sealed, sizeof(sealed));
    assert(n == 24 + sizeof(expected) && !memcmp(sealed + 24, expected, sizeof(expected)));
    sealed[n - 1] ^= 1;
    assert(!wifi_ccmp_open(&keys, sealed, n, plain, sizeof(plain), &rx));
    sealed[n - 1] ^= 1;
    assert(wifi_ccmp_open(&keys, sealed, n, plain, sizeof(plain), &rx) == sizeof(f));
    assert(rx.decrypted && !memcmp(plain, f, sizeof(f)));
    assert(wifi_ccmp_install(&keys, &key) && keys.tx == 1);
    assert(!wifi_ccmp_open(&keys, sealed, n, plain, sizeof(plain), &rx));

    /* The same PN in the management and group QoS spaces. These tags
     * independently cover the management flag, TID, key index and AAD. */
    static const uint8_t action[] = {
        0x4f,0x40,0x3d,0x3c,0x46,0x61,0xa2,0xdb,0x7e,0x69,0x72,0x51,0x7f,0x72,0x8b,0xd9,
        0x5c,0xa0,0x2d};
    put16(sealed, 0x40d0);
    memcpy(sealed + 16, sealed + 10, 6);
    memcpy(sealed + 32, action, sizeof(action));
    assert(wifi_ccmp_open(&keys, sealed, n, plain, sizeof(plain), &rx) == sizeof(f));
    assert(rx.management && !memcmp(plain + 24, "test frame!", 11));
    static const uint8_t qos[] = {
        0x6c,0x5f,0x4e,0x04,0x5f,0x3a,0xb0,0x8e,0xc4,0x05,0xd0,0x3d,0x68,0xa2,0xd1,0xac,
        0x68,0x96,0x65};
    key.type = WIFI_KEY_GROUP;
    key.index = 1;
    assert(wifi_ccmp_install(&keys, &key));
    put16(sealed, 0x4288);
    memset(sealed + 4, 255, 6);
    put16(sealed + 24, 5);
    memcpy(sealed + 26, expected, 8);
    sealed[29] |= 0x40;
    memcpy(sealed + 34, qos, sizeof(qos));
    assert(wifi_ccmp_open(&keys, sealed, n + 2, plain, sizeof(plain), &rx) == sizeof(f) + 2);
    assert(rx.key_index == 1 && !rx.management && !memcmp(plain + 26, "test frame!", 11));
    assert(!wifi_ccmp_open(&keys, sealed, n + 2, plain, sizeof(plain), &rx));
}

int main(void) {
    const uint8_t config[] = {9,4,0,0,2,0xff,0xff,0xff,0, 7,5,0x84,2,0,2,0, 7,5,5,2,0,2,0};
    struct usb_interface f;
    struct net_device network;
    assert(!rtl8821au_interface(1, config, sizeof(config) - 1, &f));
    assert(rtl8821au_interface(1, config, sizeof(config), &f));
    assert(rtl8821au_attach(&f) && rtl8821au_network(&network));
    ccmp();
    struct wifi_profile profile = {.mac = {2,0,0,0,0,1}, .ssid = "test", .ssid_length = 4};
    regs[6] = 2;
    regs[0x41a] = 0x30;
    assert(ops.start(profile.mac));
    tick();
    assert(entries == 255 && network.online() && !network.link());
    struct wifi_station *s = wifi_device_station();
    ops.scan();
    for (int i = 0; i < 1500 && !(s->state == WIFI_SCANNING && s->channel == 6); ++i) tick();
    assert(s->channel == 6 && regs[0xd04] == 6);
    /* A 2.4 GHz beacon with DS Parameter Set and a WPA2-PSK/CCMP RSN IE. */
    const uint8_t secure[] = {
        0x80,0,0,0, 255,255,255,255,255,255, 2,0,0,0,0,3, 2,0,0,0,0,3,
        [32] = 100,0,17,0, 0,4,'s','c','a','n', 1,2,0x82,0x84, 3,1,6,
        48,20,1,0, 0,15,172,4, 1,0,0,15,172,4, 1,0,0,15,172,2, 0,0};
    inject(secure, sizeof(secure), 0);
    for (int i = 0; i < 400 && s->state != WIFI_IDLE; ++i) tick();
    struct wifi_radio_view view;
    ops.snapshot(&view);
    assert(view.state == WIFI_RADIO_IDLE && view.count == 1 && view.networks[0].channel == 6);
    assert(view.networks[0].modes == (1u << WIFI_WPA2_PSK));
    assert(ops.connect(&profile));
    for (int i = 0; i < 500 && !(s->state == WIFI_SCANNING && s->channel == 116); ++i) tick();
    assert(s->channel == 116 && regs[0xd04] == 116 && !sent);
    uint8_t frame[71] = {0x80,0,0,0, 255,255,255,255,255,255, 2,0,0,0,0,2, 2,0,0,0,0,2,
                         [32] = 100,0,1,0, 0,4,'t','e','s','t', 1,3,0x8c,0x98,0xb0, 61,22,112};
    inject(frame, sizeof(frame), 0);
    assert(!s->found);
    frame[49] = 116;
    inject(frame, sizeof(frame), 0x4000);
    assert(!s->found);
    inject(frame, sizeof(frame), 0);
    assert(s->found);
    for (int i = 0; i < 12 && !sent; ++i) tick();
    assert(sent == 1 && last_fc == 0xb0);
    memcpy(frame + 4, profile.mac, 6);
    frame[0] = 0xb0;
    frame[26] = 2;
    inject(frame, 30, 0);
    assert(sent == 2 && last_fc == 0);
    frame[0] = 0x10;
    frame[24] = frame[28] = 1;
    frame[26] = 0;
    memcpy(frame + 30, frame + 42, 5);
    inject(frame, 35, 0);
    for (int i = 0; i < 8 && !network.link(); ++i) tick();
    assert(network.link());
    uint8_t packet[454] = {2,0,0,0,0,2, 2,0,0,0,0,1, 8};
    assert(network.send(packet, sizeof(packet)));
    tick();
    assert(sent == 3 && last_fc == 0x108);
    put16(frame, 0x208);
    memcpy(frame + 24, "\xaa\xaa\x03\0\0\0\x08\0\x2a", 9);
    inject(frame, 33, 0);
    network.poll(ethernet);
    assert(received == 1);
    clock_us += 1100000;
    tick();
    assert(!network.link());
    rtl8821au_detach(1);
    ops.service(NULL);
    assert(!network.online());
    puts("x64 Wi-Fi USB model, WPA2 scan, channel 116, open association, Ethernet and CCMP passed");
}
