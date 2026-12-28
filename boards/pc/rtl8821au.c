/* Realtek 0bda:a811 (RTL8811AU, the RTL8821AU driver in Linux), USB 2.
 * One RF chain, 20 MHz at 2.4 and 5 GHz. Like FreeBSD rtwn without
 * microcode, select legacy rates in the descriptor. SOS2's station handles
 * the link, the four-way handshake, protected management and CCMP in
 * software. See third_party/rtwn for hardware references and notices. */
#include "pc.h"
#include "ccmp.h"
#include "platform.h"
#include "process/kernel_io.h"
#include "wifi/device.h"
#include "wire.h"

/* The layout of the tables in FreeBSD's r21a_priv.h. */
#define nitems(a) (sizeof(a) / sizeof((a)[0]))
struct rtwn_mac_prog {
    uint16_t reg;
    uint8_t val;
};
struct rtwn_bb_prog {
    unsigned count;
    const uint16_t *reg;
    const uint32_t *val;
    uint8_t cond[3];
    const struct rtwn_bb_prog *next;
};
struct rtwn_agc_prog {
    unsigned count;
    const uint32_t *val;
    uint8_t cond[3];
    const struct rtwn_agc_prog *next;
};
struct rtwn_rf_prog {
    unsigned count;
    const uint8_t *reg;
    const uint32_t *val;
    uint8_t cond[3];
    const struct rtwn_rf_prog *next;
};
#include "../../third_party/rtwn/r21a_priv.h"

enum {
    SYS_FUNC = 0x02, APS = 0x04, EFUSE_CTRL = 0x30, EFUSE_ACCESS = 0xcf,
    CR = 0x100, MSR = 0x102, TRXDMA = 0x10c, LLT = 0x1e0, RQPN = 0x200,
    RRSR = 0x440, RCR = 0x608, MAC = 0x610, BSSID = 0x618, RX_DATA = 0x6a4,
    RF_WRITE = 0xc90, PINMUX = 0xcb0, INVERT = 0xcb4,
    /* Management, data, broadcast, multicast, own unicast. Keep IV and
     * MIC for software decryption, append PHY information, omit FCS. */
    RECEIVE = 0x7420280e,
    FILTER_BSSID = 0xc0,
    RX_BYTES = 16384, TX_DESC = 40, TX_SLOTS = 32
};

static struct usb_endpoint in, out;
/* Passive scans only, including the Dell's 5580 MHz primary channel.
 * A saved SSID is searched afresh, so it can follow a channel change. */
static const uint8_t channels[] = {
    36, 40, 44, 48, 52, 56, 60, 64, 100, 104, 108, 112, 116, 120, 124, 128,
    132, 136, 140, 144, 149, 153, 157, 161, 165, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 0};
static bool selected, started, fault;
static unsigned band;
/* The 5 GHz access point's last beacon, 0 for none since the scan began or
 * once it announced a move, and the last service step. */
static uint64_t last_beacon, last_service;
static uint8_t rom[512], rate, basic_rate;
static struct wifi_ccmp keys;

/* A single pipe per direction. Map all TX queues to the high queue (EP5).
 * Check the actual descriptors, including alternate setting, before
 * configuration. A different Realtek product cannot reach this path. */
bool rtl8821au_interface(unsigned slot, const uint8_t *config, unsigned length,
                         struct usb_interface *f) {
    bool active = false;
    *f = (struct usb_interface){.class = 0xff};
    for (unsigned i = 0; i < length;) {
        const uint8_t *d = config + i;
        if (length - i < 2 || d[0] < 2 || d[0] > length - i) return false;
        if (d[1] == 4) {
            active = d[0] >= 9 && !d[2] && !d[3] && d[5] == 0xff;
        } else if (active && d[1] == 5 && d[0] >= 7 && (d[3] & 3) == 2 && le16(d + 4) == 512) {
            if (d[2] == 0x84) f->in = (struct usb_endpoint){slot, 9, 512};
            if (d[2] == 0x05) f->out = (struct usb_endpoint){slot, 10, 512};
        }
        i += d[0];
    }
    return f->in.dci && f->out.dci;
}

bool rtl8821au_attach(const struct usb_interface *f) {
    if (in.slot) return false;
    in = f->in;
    out = f->out;
    if (selected) wifi_device_returned();
    return true;
}

void rtl8821au_detach(unsigned slot) {
    if (in.slot != slot) return;
    in.slot = out.slot = 0;
    if (selected) {
        fault = true;
        wifi_device_fail("USB Wi-Fi unplugged");
    }
}

/* All register accesses are vendor request 5, address in wValue.
 * A failed transfer poisons the rest of the sequence, including after
 * a disconnect while yielding. Never use DMA on the worker's stack. */
static uint32_t value __attribute__((aligned(4)));

static uint32_t read_reg(unsigned reg, unsigned size) {
    if (!fault && in.slot && usb_control(in.slot, 0xc0, 5, reg, 0, &value, size, 250000))
        return value & (UINT32_MAX >> (32 - 8 * size));
    fault = true;
    return 0;
}

static void write_reg(unsigned reg, uint32_t v, unsigned size) {
    if (fault) return;
    value = v;
    if (!in.slot || !usb_control(in.slot, 0x40, 5, reg, 0, &value, size, 250000)) fault = true;
}

static void w8(unsigned reg, uint8_t v) { write_reg(reg, v, 1); }
static void w16(unsigned reg, uint16_t v) { write_reg(reg, v, 2); }
static void w32(unsigned reg, uint32_t v) { write_reg(reg, v, 4); }
static void bits8(unsigned reg, uint8_t clear, uint8_t set) {
    w8(reg, (read_reg(reg, 1) & ~clear) | set);
}
static void bits32(unsigned reg, uint32_t clear, uint32_t set) {
    w32(reg, (read_reg(reg, 4) & ~clear) | set);
}

static void address(unsigned reg, const uint8_t mac[6]) {
    w32(reg, le32(mac));
    w16(reg + 4, le16(mac + 4));
}

static uint32_t wait_bits(unsigned reg, uint32_t mask, uint32_t match) {
    uint64_t end = time_us() + 250000;
    while (!fault && time_us() < end) {
        uint32_t v = read_reg(reg, 4);
        if ((v & mask) == match) return v;
        delay_us(10);
    }
    if (!fault) pc_log("rtl8821au: register %x timed out", reg);
    fault = true;
    return 0;
}

/* Read-only eFuse map. An extended header supplies the high offset
 * bits, followed by the present pairs of bytes in an eight-byte row. */
static uint8_t efuse(unsigned *offset) {
    if (*offset >= 512 || fault) {
        fault = true;
        return 0xff;
    }
    bits32(EFUSE_CTRL, 0x8003ff00, (*offset)++ << 8);
    uint32_t v = wait_bits(EFUSE_CTRL, 1u << 31, 1u << 31);
    return fault ? 0xff : (uint8_t)v;
}

static bool read_rom(void) {
    w8(EFUSE_ACCESS, 0x69);
    bits8(SYS_FUNC + 1, 0, 0x10);
    bits8(0x08, 0, 0x22);
    memset(rom, 0xff, sizeof(rom));
    for (unsigned at = 0; !fault;) {
        uint8_t h = efuse(&at);
        if (h == 0xff) break;
        unsigned row = h >> 4;
        if ((h & 31) == 15) {
            row = h >> 5;
            h = efuse(&at);
            if ((h & 15) == 15) continue;
            row |= (h & 0xf0) >> 1;
        }
        if (row >= sizeof(rom) / 8) {
            w8(EFUSE_ACCESS, 0);
            return false;
        }
        for (unsigned i = 0; i < 4; ++i)
            if (!(h & (1 << i))) {
                rom[row * 8 + i * 2] = efuse(&at);
                rom[row * 8 + i * 2 + 1] = efuse(&at);
            }
    }
    w8(EFUSE_ACCESS, 0);
    return !fault && le16(rom) == 0x8129;
}

static uint8_t setting(unsigned at, uint8_t fallback) {
    return rom[at] == 0xff ? fallback : rom[at];
}

/* WLAN suspend -> card emulation -> active. Release isolation only
 * after the analog supply has settled. */
static bool power_on(void) {
    bits8(APS + 1, 0x88, 0);
    bits8(0x4a, 1, 0);
    bits8(APS + 1, 0x18, 0);
    bits8(0x20, 0, 1);
    bits8(0x67, 0x10, 0);
    delay_us(1000);
    bits8(0, 0x20, 0);
    bits8(APS + 1, 0x1c, 0);
    wait_bits(APS, 0x20000, 0x20000);
    bits8(APS + 2, 0, 1);
    bits8(APS + 1, 0x98, 1);
    wait_bits(APS, 0x100, 0);
    bits8(0x4f, 0, 1); /* antenna switch controlled by baseband */
    bits8(0x67, 0, 0x30);
    bits8(0x25, 0x40, 0);
    bits8(0x49, 0, 2);
    bits8(0x63, 0, 2);
    bits8(0x62, 2, 0);
    bits8(0x58, 0, 1);
    bits8(0x5a, 0, 2);
    w8(0x2e, 0x82);
    bits8(0x10, 0, 0x40);
    w16(CR, 0);
    w16(CR, 0x43f); /* DMA, protocol, scheduler and timer, no HW crypto */
    if (read_reg(0xf0, 4) & (1 << 24)) bits8(0x7c, 0, 0x40);
    return !fault;
}

static bool initialize_mac(const uint8_t mac[6]) {
    for (unsigned i = 0; i < nitems(rtl8821au_mac); ++i)
        w8(rtl8821au_mac[i].reg, rtl8821au_mac[i].val);
    /* Packet-buffer linked list. Pages 0-243 end at FF, 244-254 form
     * the reserved ring. Public and high queues share the transmit side. */
    for (unsigned i = 0; i < 255 && !fault; ++i) {
        unsigned next = i == 243 ? 255 : i == 254 ? 244 : i + 1;
        w32(LLT, 1u << 30 | i << 8 | next);
        wait_bits(LLT, 3u << 30, 0);
    }
    w8(0x214, 0);
    w32(RQPN, 1u << 31 | 219 << 16 | 24);
    static const uint16_t bounds[] = {0x424, 0x425, 0x45d, 0x114, 0x209};
    for (unsigned i = 0; i < nitems(bounds); ++i) w8(bounds[i], 244);
    w8(0x457, 252);
    w8(0x229, 252);
    bits8(0x22a, 0, 2);
    w16(TRXDMA, 0xfff0);
    w16(0x116, 0x3e7f);
    bits8(0x20d, 0, 2);
    w8(0x60f, 4); /* 32 bytes of PHY information */
    w32(0xb0, 0);
    w32(0xb8, 0);
    w8(MSR, 0);
    address(MAC, mac);
    w16(0x680, 0); /* SECCFG */
    w32(RCR, RECEIVE);
    w32(0x620, UINT32_MAX); /* multicast address filter, both halves */
    w32(0x624, UINT32_MAX);
    w16(0x6a0, 0xffff);
    w16(0x6a2, 0);
    w16(RX_DATA, 0);
    w16(0x42a, 0x3030);
    w16(0x428, 0x100a);
    w16(0x63a, 0x100a);
    w16(0x514, 0x100a);
    w16(0x516, 0x100a);
    w32(0x504, 0x005ea324);
    w8(0x55c, 0x50);
    w8(0x638, 0x50);
    w8(0x640, 0x80);
    w8(0x420, 0x80);
    w32(0x460, 0x03087777); /* fast EDCA */
    bits8(0x208, 0xf0, 0x60);
    w8(0x228, 12);
    w16(0x280, 0x1001); /* USB receive aggregation threshold and timer */
    bits8(TRXDMA, 0, 4);
    w16(0x288, 0x7400);
    w8(0x289, 0xf5);
    bits8(0x290, 0x30, 0x1e); /* high speed, 512-byte USB packets */
    w8(0x60c, 0x18);
    bits8(0x1c, 0, 0x60);
    bits8(CR, 0, 0xc0);
    return !fault;
}

static bool matches(const uint8_t cond[3], unsigned board) {
    if (!cond[0]) return true;
    for (unsigned i = 0; i < 3 && cond[i]; ++i)
        if (cond[i] == board) return true;
    return false;
}

static void rf_write(unsigned reg, uint32_t v) {
    w32(RF_WRITE, reg << 20 | (v & 0xfffff));
    delay_us(1);
}

static bool initialize_phy(void) {
    uint8_t pa = setting(0xbc, 0), crystal = setting(0xb9, 0x20) & 63;
    bool lna = setting(0xbd, 0) & 8;
    unsigned board = (pa & 1 ? R21A_COND_EXT_PA_5G : 0) |
                     (setting(0xbf, 0) & 8 ? R21A_COND_EXT_LNA_5G : 0) |
                     (read_reg(0x68, 4) & 0x40000 ? R21A_COND_BT : 0);
    if (!board && !lna && !(pa & 0x10)) board = R21A_COND_BOARD_DEF;
    bits8(SYS_FUNC, 0, 4);
    bits8(SYS_FUNC, 0, 3);
    w8(0x1f, 7);
    w8(0x76, 7);
    for (unsigned i = 0; i < nitems(rtl8821au_bb); ++i) {
        const struct rtwn_bb_prog *p = &rtl8821au_bb[i];
        for (unsigned j = 0; j < p->count && !fault; ++j) {
            w32(p->reg[j], p->val[j]);
            delay_us(1);
        }
    }
    for (unsigned i = 0; i < nitems(rtl8821au_agc); ++i) {
        const struct rtwn_agc_prog *p = &rtl8821au_agc[i];
        while (!matches(p->cond, board)) p = p->next;
        for (unsigned j = 0; j < p->count && !fault; ++j) {
            w32(0x81c, p->val[j]);
            delay_us(1);
        }
    }
    w32(0xc50, 0x22);
    delay_us(1);
    w32(0xc50, 0x20);
    bits32(0x2c, 0xfff000, (crystal | crystal << 6) << 12);
    for (unsigned i = 0; rtl8821au_rf[i].reg; ++i) {
        const struct rtwn_rf_prog *p = &rtl8821au_rf[i];
        while (!matches(p->cond, board)) p = p->next;
        for (unsigned j = 0; j < p->count && !fault; ++j) {
            if (p->reg[j] > 0xf8) kernel_io_pause(p->val[j]); /* RF calibration */
            else rf_write(p->reg[j], p->val[j]);
        }
    }
    w16(0x668, read_reg(0x668, 2) & ~0x180);
    w8(0x483, 0);
    bits32(0x8ac, 0x003003c3, 0x00300200);
    bits32(0x8c4, 0x40000000, 0);
    bits32(0x848, 0x03c00000, 0x02000000);
    w8(0x4e, 0x82);
    bits32(0x878, 0, 0x2000);
    w32(0x4cc, 0x0201ffff);
    w8(0x652, 0);
    bits8(0x40, 0x20, 0);
    bits8(0x4c6, 8, 0);
    w8(0x2bf, 1);
    w8(0x70, 0);
    w8(0x3e, 0);
    return !fault;
}

/* Change the antenna switch, AGC bank and the calibrated baseband
 * swing together. At 5 GHz disable the CCK path altogether. */
static void set_band(bool five) {
    bool lna = !five && (setting(0xbd, 0) & 8);
    bits32(INVERT, 0x00500000, lna ? 0x00100000 : 0);
    bits32(PINMUX, 0xf7f7, five ? 0x5747 : lna ? 0x7272 : 0x7777);
    if (five) {
        w8(0x454, 0x80);
        uint64_t until = time_us() + 100000;
        while (!fault && (read_reg(0x41a, 2) & 0x30) != 0x30) {
            if (time_us() >= until) fault = true;
            delay_us(25);
        }
    }
    bits32(0x808, 0x30000000, five ? 0x20000000 : 0x30000000);
    bits32(0x80c, 0xf0, five ? 0 : 0x10);
    bits32(0xa04, 0x0f000000, five ? 0x0f000000 : 0x01000000);
    static const uint32_t swing[] = {0x200, 0x16a, 0x101, 0xb6};
    uint32_t scale = swing[setting(five ? 0xc7 : 0xc6, 0) & 3] << 21;
    bits32(0xc1c, 0xffe00f00, scale | (five ? 0x100 : 0));
    w16(RRSR, five ? 0x150 : 0x15f);
    if (!five) w8(0x454, 0);
    band = five ? 5 : 2;
}

static bool tune(unsigned channel) {
    if (!channel || !memchr(channels, channel, sizeof(channels))) return false;
    bool five = channel > 14;
    if (band != (five ? 5u : 2u)) set_band(five);
    uint32_t area = !five ? 0x12d40000 : channel <= 48 ? 0x09280000 :
                    channel <= 64 ? 0x08a60000 : channel <= 116 ? 0x08a40000 : 0x08240000;
    bits32(0x860, 0x1ffe0000, area);
    /* Preserve the calibrated RF_CHNLBW bits outside band, width and
     * channel. The 8821A uses the delayed HSSI readback path. */
    unsigned port = read_reg(0xc00, 4) & 4 ? 0xd04 : 0xd08;
    bits32(0x8b0, 0xff, 0x18);
    delay_us(20);
    uint32_t previous = read_reg(port, 4) & 0xfffff;
    if (previous == 0xfffff || !previous) return false;
    uint32_t range = !five ? 0 : channel <= 64 ? 0x10100 : channel <= 140 ? 0x30100 : 0x50100;
    rf_write(0x18, (previous & ~0x70fff) | range | 0xc00 | channel);

    /* Path A's factory power by channel group, plus the signed OFDM
     * adjustment. The 5 GHz table follows 18 bytes of 2.4 GHz data. */
    static const uint8_t limits[] = {42, 48, 58, 64, 106, 114, 122, 130, 138, 144, 155, 161, 171};
    unsigned group = 0;
    if (five) {
        while (group < nitems(limits) && channel > limits[group]) ++group;
        if (group == nitems(limits)) return false;
    } else {
        group = channel <= 2 ? 0 : channel <= 5 ? 1 : channel <= 8 ? 2 : 3;
        int cck = setting(0x10 + group, 0x20);
        if (cck > 63) return false;
        w32(0xc20, 0x01010101u * cck);
    }
    int delta = setting(five ? 0x30 : 0x1b, 0) & 15;
    if (delta >= 8) delta -= 16;
    int ofdm = setting((five ? 0x22 : 0x16) + group, 0x20) + delta;
    if (ofdm < 0) ofdm = 0;
    if (ofdm > 63) ofdm = 63;
    w32(0xc24, 0x01010101u * ofdm);
    w32(0xc28, 0x01010101u * ofdm);
    delay_us(1000);
    return !fault;
}

/* Choose a basic rate for management and a conservative advertised OFDM
 * rate (up to 12 Mb/s) for data. No firmware rate adaptation. */
static bool rates(const struct wifi_station *s) {
    static const uint8_t units[] = {2, 4, 11, 22, 12, 18, 24, 36, 48, 72, 96, 108};
    unsigned supported = 0, basic = 0;
    for (unsigned i = 0; i < s->rate_count; ++i)
        for (unsigned j = band == 5 ? 4 : 0; j < nitems(units); ++j)
            if ((s->rates[i] & 127) == units[j]) {
                supported |= 1u << j;
                if (s->rates[i] & 128) basic |= 1u << j;
            }
    if (!supported) return false;
    if (!basic) basic = supported & -supported;
    w16(RRSR, basic);
    basic_rate = __builtin_ctz(basic);
    rate = basic_rate;
    for (unsigned i = 0; i <= 6; ++i)
        if (supported & (1u << i)) rate = i;
    return true;
}

static int configure(enum wifi_action action, const struct wifi_station *s, uint64_t) {
    switch (action) {
        case WIFI_LINK_IDLE:
        case WIFI_DELETE_BSS:
        case WIFI_SCAN_INIT:
            wipe(&keys, sizeof(keys));
            last_beacon = 0;
            w16(RX_DATA, 0);
            w8(MSR, 0);
            w8(0x550, 0x10); /* ignore other networks' TSFs during scans */
            w32(RCR, RECEIVE);
            break;
        case WIFI_SCAN_START:
            if (!tune(s->channel)) return -1;
            break;
        case WIFI_JOIN:
            if (!tune(s->channel) || !rates(s)) return -1;
            address(BSSID, s->bssid);
            w16(0x554, s->beacon_interval);
            w32(RCR, RECEIVE | FILTER_BSSID);
            w8(MSR, 2); /* infrastructure station */
            break;
        case WIFI_LINK:
            w8(0x553, 1); /* reset TSF and synchronize to AP */
            w8(0x550, 8);
            w16(RX_DATA, 0xffff);
            break;
        case WIFI_INSTALL_KEY:
            if (!s->install_key || !wifi_ccmp_install(&keys, s->install_key)) return -1;
            break;
        default: break; /* host station owns the BSS and peer state */
    }
    return fault ? -1 : 1;
}

/* lwIP may enqueue on the main loop. Only the serialized service worker
 * may touch the USB rings, run CCMP or install a key. */
struct packet {
    unsigned size;
    bool data;
    uint8_t bytes[1600];
};
static struct packet queue[TX_SLOTS];
static unsigned head, queued, receiving;
static uint8_t tx[2048] __attribute__((aligned(2048)));
static uint8_t rx[2][RX_BYTES] __attribute__((aligned(RX_BYTES)));
static uint8_t plain[2320];

static bool send(const void *frame, unsigned size, bool data) {
    if (fault || !started || queued == TX_SLOTS || size < 24 || size > sizeof(queue[0].bytes))
        return false;
    struct packet *p = &queue[(head + queued) % TX_SLOTS];
    p->size = size;
    p->data = data;
    memcpy(p->bytes, frame, size);
    ++queued;
    return true;
}

static bool drained(void) { return !queued; }

static bool transmit(const struct packet *p) {
    bool protected = p->bytes[1] & 0x40;
    unsigned size = p->size + (protected ? 16 : 0);
    /* Eight bytes of packet offset avoid needing a terminating zero-length
     * USB transfer for exact multiples of the max packet size. */
    unsigned pad = (TX_DESC + size) % out.max_packet ? 0 : 8;
    uint8_t *frame = tx + TX_DESC + pad;
    memset(tx, 0, TX_DESC + pad);
    if (protected) {
        if (wifi_ccmp_seal(&keys, p->bytes, p->size, frame, sizeof(tx) - TX_DESC - pad) != size)
            return false;
    } else memcpy(frame, p->bytes, size);
    put16(tx, size);
    tx[2] = TX_DESC;
    tx[3] = 0x8c | (frame[4] & 1); /* OWN, first and last segment */
    tx[5] = p->data ? 0 : 0x12; /* best effort or management queue */
    tx[6] = band == 5 ? 7 : 6; /* legacy OFDM or 11bg */
    tx[7] = pad / 8;
    put32(tx + 8, 1 << 16); /* break aggregation */
    put32(tx + 12, 1 << 8); /* use descriptor rate */
    put32(tx + 16, (p->data ? rate : basic_rate) | 0x1f00 | 1 << 17 | 7 << 18);
    put32(tx + 36, (uint32_t)(le16(frame + 22) >> 4) << 12);
    uint16_t checksum = 0;
    for (unsigned i = 0; i < 32; i += 2) checksum ^= le16(tx + i);
    put16(tx + 28, checksum);
    return usb_bulk(&out, tx, TX_DESC + pad + size, 500000);
}

static void receive(const uint8_t *frame, unsigned size) {
    struct wifi_rx_status status = {0};
    if (size < 24 || size > sizeof(plain)) return;
    if (frame[1] & 0x40) {
        struct wifi_station *s = wifi_device_station();
        if (memcmp(frame + 10, s->bssid, 6) ||
            (!(frame[4] & 1) && memcmp(frame + 4, s->profile.mac, 6)))
            return;
        size = wifi_ccmp_open(&keys, frame, size, plain, sizeof(plain), &status);
        if (!size) return;
        frame = plain;
    }
    wifi_device_receive(frame, size, &status);
    struct wifi_station *s = wifi_device_station();
    if (band == 5 && s->found && size >= 36 && frame[0] == 0x80 &&
        !memcmp(frame + 10, s->bssid, 6) && !memcmp(frame + 16, s->bssid, 6)) {
        last_beacon = time_us();
        /* An AP announcing a move: stop sending immediately. The station
         * rediscovers the new primary passively, even if the SSID moved bands. */
        for (unsigned i = 36; i + 2 <= size && i + 2 + frame[i + 1] <= size;
             i += 2 + frame[i + 1])
            if ((frame[i] == 37 && frame[i + 1] == 3) || (frame[i] == 60 && frame[i + 1] == 4))
                last_beacon = 0;
    }
    if (frame == plain) wipe(plain, sizeof(plain));
}

/* USB aggregates have an eight-byte stride. Skip bad FCS/ICV, hardware
 * reports and truncated records before handing any MPDU to the station. */
static void aggregate(const uint8_t *p, unsigned length) {
    while (!fault && length >= 24) {
        uint32_t info = le32(p);
        unsigned size = info & 0x3fff;
        unsigned offset = 24 + ((info >> 16) & 15) * 8 + ((info >> 24) & 3);
        if (!size || offset + size > length) break;
        if (!(info & 0xc000) && !(le32(p + 8) & (1 << 28))) receive(p + offset, size);
        unsigned next = (offset + size + 7) & ~7u;
        if (next >= length) break;
        p += next;
        length -= next;
    }
}

static bool poll_rx(void) {
    for (unsigned i = 0; i < 16 && !fault; ++i) {
        uint32_t bytes;
        int result = usb_receive_poll(&in, RX_BYTES, &bytes);
        if (!result) return true;
        if (result < 0) return false;
        unsigned completed = receiving;
        receiving ^= 1;
        if (!usb_receive_start(&in, rx[receiving], RX_BYTES)) return false;
        aggregate(rx[completed], bytes);
    }
    return !fault;
}

static const char *start(void) {
    if (!in.slot) return "USB Wi-Fi unplugged";
    fault = false;
    band = receiving = 0;
    last_beacon = 0;
    return 0;
}

static bool ready(void) { return started && !fault; }

static void stop(void) {
    if (in.slot) {
        if (!fault) w8(CR, 0);
        usb_receive_stop(&in);
        (void)usb_clear_halt(&out);
    }
    started = false;
    queued = head = 0;
    wipe(&keys, sizeof(keys));
    wipe(queue, sizeof(queue));
    wipe(plain, sizeof(plain));
    wipe(tx, sizeof(tx));
}

static uint64_t service(void) {
    if (!started) {
        const char *error = !read_rom() ? "RTL8821AU calibration data unavailable"
                            : !power_on() ? "RTL8821AU power-up failed"
                            : !initialize_mac(wifi_device_mac()) ? "RTL8821AU MAC setup failed"
                            : !initialize_phy() || !tune(1) ? "RTL8821AU radio setup failed"
                            : !usb_receive_start(&in, rx[0], RX_BYTES) ? "Wi-Fi receive failed"
                            : 0;
        if (error) wifi_device_fail(error);
        else started = true;
        pc_log("rtl8821au: %s", error ? error : "ready");
        return 1000;
    }
    if (!wifi_device_seed()) return 20000;
    bool running = wifi_device_begin();
    /* Time in which the kernel was busy elsewhere is not the access point's
     * silence. */
    uint64_t now = time_us(), gap = now - last_service;
    last_service = now;
    if (last_beacon && gap > 100000)
        last_beacon = last_beacon + gap < now ? last_beacon + gap : now;
    if (!poll_rx()) {
        wifi_device_fail("USB Wi-Fi receive failed");
        return 0;
    }
    if (!running) return 20000;
    struct wifi_station *s = wifi_device_station();
    if (band == 5 && s->state == WIFI_ONLINE &&
        (!last_beacon || time_us() - last_beacon > 1000000)) {
        wipe(queue, sizeof(queue));
        queued = 0;
        wifi_station_reconnect(s, "5 GHz beacon lost or channel changed", time_us());
    }
    wifi_device_poll();
    for (unsigned i = 0; i < 16 && queued && !fault; ++i) {
        if (!transmit(&queue[head])) {
            wifi_device_fail("USB Wi-Fi transmit failed");
            return 0;
        }
        wipe(&queue[head], sizeof(queue[head]));
        head = (head + 1) % TX_SLOTS;
        --queued;
    }
    return queued ? 0 : 1000;
}

bool rtl8821au_network(struct net_device *device) {
    static const struct wifi_radio radio = {
        .start = start, .service = service, .stop = stop, .ready = ready,
        .configure = configure, .send = send, .drained = drained, .channels = channels};
    if (!in.slot) return false;
    selected = true;
    wifi_device_init(&radio, device);
    return true;
}
