/* The connectivity subsystem (CONNSYS: Wi-Fi, Bluetooth and GPS inside the
 * MT6765, with the MT6631 radio chip), started as MediaTek's mt6765 WMT
 * driver and wmt_launcher start it (wmt_drv.ko, mtk_wcn_consys_hw.c,
 * mt6765.c, wmt_ic_soc.c, stp_core.c; checked against Android's log): the
 * supplies, the radio chip's pins, the power domain, the subsystem's memory
 * with its MCU, Wi-Fi and Bluetooth RAM code, the CPU out of reset; then over
 * BTIF in STP framing the ROM patch, the WMT reset and setup, and RF
 * calibration. Wi-Fi itself then runs over its own DMA rings (wifi.c).
 * Everything is polled. */
#include "gta7lite.h"
#include "process/kernel_io.h"
#include "platform.h"
#include "wire.h"
#include "boot/memory.h"
#include "boot/runtime_files.h"
#include <string.h>

enum {
    /* The radio chip's interface pins and their driving (mt6765.h) */
    GPIO = 0x10005000,
    DRIVING = 0x10002c00,
    PROTECTEN_STA1 = 0x228, /* infracfg's */
    PROTECTEN_SET = 0x2a0,
    PROTECTEN_CLR = 0x2a4,
    PROTECTEN_STA1_1 = 0x258,
    PROTECTEN_1_SET = 0x2a8,
    PROTECTEN_1_CLR = 0x2ac,
    EMI_MAPPING = 0x380,      /* the subsystem's view of DRAM: base >> 24 */
    EMI_PERI_MAPPING = 0x388, /* and of the peripherals */
    IFR_BTIF = 1u << 31,
    SPM = 0x10006000,
    POWERON_CONFIG_EN = 0x000,
    PWR_STATUS = 0x180,
    PWR_STATUS_2ND = 0x184,
    CONN_PWR_CON = 0x32c,
    PWR_RST_B = 1u << 0,
    PWR_ISO = 1u << 1,
    PWR_ON = 1u << 2,
    PWR_ON_2ND = 1u << 3,
    PWR_CLK_DIS = 1u << 4,
    CONN_STA = 1u << 1,
    TOPRGU_SWSYSRST = 0x10007018,
    CONN_CPU_RESET = 1u << 12,
    RGU_KEY = 0x88u << 24,
    CONN_MCU = 0x18002000,
    CONN_TOP_MISC_OFF = 0x180b1000,
    IP_VERSION = 0x10020300,
    ROM_DELSEL = 0x114,
    SW_IRQ = 0x150,
    EMI_CTRL = (1u << 0) | (1u << 15) | (1u << 21),
    ROM_WORD = 0x600,
    ROM_READY = 0x1d1e,
    RAM_CODE_HEADER = 48, /* struct wmt_rom_patch */
    /* BTIF (btif_priv.h), polled: no interrupts, no DMA */
    BTIF = 0x1100c000,
    BTIF_DATA = 0x00,
    BTIF_IER = 0x04,
    BTIF_FIFOCTRL = 0x08,
    BTIF_FAKELCR = 0x0c,
    BTIF_LSR = 0x14,
    BTIF_DMA_EN = 0x4c,
    BTIF_TRI_LVL = 0x60,
    BTIF_WAK = 0x64,
    BTIF_HANDSHAKE = 0x6c,
    LSR_DR = 1u << 0,
    LSR_TEMT = 1u << 6,
    STP_WMT = 4,
    PATCH_HEADER = 28 + 2, /* struct WMT_PATCH and its checksum */
    PACE_US = 100,         /* between 16-byte bursts into BTIF (btif_put) */
    SETTLE_US = 20000,     /* after an answer, before the next command (settle) */
};

static const char *const ram_codes[] = {"/firmware/connsys/soc1_0_ram_mcu_1_1_hdr.bin",
                                        "/firmware/connsys/soc1_0_ram_wifi_1_1_hdr.bin",
                                        "/firmware/connsys/soc1_0_ram_bt_1_1_hdr.bin"};
static bool reserved, powered;

static uint32_t rd(uintptr_t a) { return mmio_read32(a); }

static void wr(uintptr_t a, uint32_t v) { mmio_write32(a, v); }

/* The subsystem's memory and Wi-Fi's DMA pool where Linux would put the
 * device tree's consys and wifi reservations (16 MiB-aligned, below
 * 0xC0000000), kept out of every later allocation. */
void gta7lite_connsys_reserve(struct platform_devices *d) {
    static const struct memory_region regions[] = {
        {GTA7LITE_CONNSYS_EMI, GTA7LITE_CONNSYS_EMI_SIZE},
        {GTA7LITE_WIFI_POOL, GTA7LITE_WIFI_POOL_SIZE}};
    if (d->reserved_region_count + 2 > MAX_RESERVED_REGIONS) return;
    for (unsigned i = 0; i < 2; ++i)
        if (!boot_memory_available(d, regions[i].start, regions[i].size) ||
            regions_overlap(regions[i], d->initrd))
            return;
    for (unsigned i = 0; i < 2; ++i) d->reserved_regions[d->reserved_region_count++] = regions[i];
    reserved = true;
}

bool gta7lite_connsys_reserved(void) { return reserved; }

void gta7lite_copy_words(uintptr_t to, const uint8_t *from, uint32_t n) {
    for (uint32_t i = 0; i < n; i += 4) {
        uint32_t w = 0;
        for (unsigned b = 0; b < 4 && i + b < n; ++b) w |= (uint32_t)from[i + b] << 8 * b;
        wr(to + i, w);
    }
}

/* The subsystem's memory, zeroed, with the RAM code where wmt_launcher puts
 * it: the header's address without its low byte, which wmt_launcher clears
 * (11 00 08 f0: offset 0x80000), then the remap registers. */
static const char *memory(void) {
    for (uint32_t i = 0; i < GTA7LITE_CONNSYS_EMI_SIZE; i += 4) wr(GTA7LITE_CONNSYS_EMI + i, 0);
    for (unsigned i = 0; i < sizeof(ram_codes) / sizeof(ram_codes[0]); ++i) {
        const struct runtime_file *f = runtime_file_find(ram_codes[i]);
        if (!f || f->size <= RAM_CODE_HEADER) return "Wi-Fi RAM code missing";
        const uint8_t *data = runtime_file_data(f);
        uint64_t offset = le32(data + 24) & 0xffff00u, size = f->size - RAM_CODE_HEADER;
        uint64_t padded = (size + 3u) & ~3ull;
        if (data[22] != 0x8a || offset > GTA7LITE_CONNSYS_EMI_SIZE ||
            padded > GTA7LITE_CONNSYS_EMI_SIZE - offset)
            return "Wi-Fi RAM code invalid";
        gta7lite_copy_words(GTA7LITE_CONNSYS_EMI + (uintptr_t)offset, data + RAM_CODE_HEADER,
                            (uint32_t)size);
    }
    wr(INFRACFG + EMI_MAPPING,
       (rd(INFRACFG + EMI_MAPPING) & 0xfffff000u) | (GTA7LITE_CONNSYS_EMI >> 24 & 0xfff));
    wr(INFRACFG + EMI_PERI_MAPPING,
       (rd(INFRACFG + EMI_PERI_MAPPING) & 0xf000ffffu) | ((0x10003000u >> 24 & 0xfff) << 16));
    barrier();
    return 0;
}

/* Power-on as mtk_wcn_consys_hw_reg_ctrl(1) for mt6765, with the memory in
 * place first, as wmt_launcher leaves it before the power-on. */
static const char *power_on(void) {
    const char *error = memory();
    if (error) return error;
    if (!gta7lite_connsys_supplies()) return "Wi-Fi supplies failed";
    /* The radio chip's interface pins (consys_set_if_pinmux) */
    wr(GPIO + 0x3f0, (rd(GPIO + 0x3f0) & 0xffffff88u) | 0x00000011u);
    wr(GPIO + 0x3e0, (rd(GPIO + 0x3e0) & 0x8888888fu) | 0x11111110u);
    wr(DRIVING + 0x0, (rd(DRIVING + 0x0) & 0xc703ffffu) | 0x08240000u);
    wr(DRIVING + 0x10, (rd(DRIVING + 0x10) & 0xfffffff8u) | 0x1u);
    barrier();
    delay_us(150);
    if (!gta7lite_connsys_crystal_supply()) return "Wi-Fi crystal supply failed";
    /* The CPU held in reset, then its power domain (spm_mtcmos_ctrl_conn_pwr)
     * and bus protection off (spm_mtcmos_ctrl_conn_bus_prot). */
    wr(TOPRGU_SWSYSRST, rd(TOPRGU_SWSYSRST) | CONN_CPU_RESET | RGU_KEY);
    barrier();
    powered = true;
    wr(SPM + POWERON_CONFIG_EN, (0xb16u << 16) | 1);
    wr(SPM + CONN_PWR_CON, rd(SPM + CONN_PWR_CON) | PWR_ON);
    wr(SPM + CONN_PWR_CON, rd(SPM + CONN_PWR_CON) | PWR_ON_2ND);
    barrier();
    uint64_t start = time_us();
    while (!(rd(SPM + PWR_STATUS) & CONN_STA) || !(rd(SPM + PWR_STATUS_2ND) & CONN_STA))
        if (time_us() - start > 20000) return "Wi-Fi power domain did not start";
    wr(SPM + CONN_PWR_CON, rd(SPM + CONN_PWR_CON) & ~PWR_CLK_DIS);
    wr(SPM + CONN_PWR_CON, rd(SPM + CONN_PWR_CON) & ~PWR_ISO);
    wr(SPM + CONN_PWR_CON, rd(SPM + CONN_PWR_CON) | PWR_RST_B);
    barrier();
    wr(INFRACFG + PROTECTEN_CLR, (1u << 14) | (1u << 16));
    wr(INFRACFG + PROTECTEN_CLR, 1u << 13);
    wr(INFRACFG + PROTECTEN_1_CLR, 1u << 18);
    barrier();
    start = time_us();
    while ((rd(INFRACFG + PROTECTEN_STA1) & ((1u << 13) | (1u << 14) | (1u << 16))) ||
           (rd(INFRACFG + PROTECTEN_STA1_1) & (1u << 18)))
        if (time_us() - start > 10000) return "Wi-Fi bus protection stuck";
    barrier();
    delay_us(10);
    /* The version (polling_consys_chipid), its memory, ROM delay and EMI
     * control, then the CPU out of reset until its ROM is idle. */
    unsigned tries = 0;
    while (rd(CONN_TOP_MISC_OFF + 0x10) != IP_VERSION) {
        if (++tries > 10) return "Wi-Fi subsystem not responding";
        kernel_io_pause(20000);
    }
    wr(CONN_MCU + ROM_DELSEL, (rd(CONN_MCU + ROM_DELSEL) & 0xffff0000u) | 0x17);
    wr(CONN_MCU + SW_IRQ, rd(CONN_MCU + SW_IRQ) | EMI_CTRL);
    /* Not taken for idle by what an earlier run left. */
    if (rd(CONN_MCU + ROM_WORD)) wr(CONN_MCU + ROM_WORD, 0);
    barrier();
    wr(TOPRGU_SWSYSRST, (rd(TOPRGU_SWSYSRST) & ~CONN_CPU_RESET) | RGU_KEY);
    barrier();
    start = time_us();
    while (rd(CONN_MCU + ROM_WORD) != ROM_READY) {
        if (time_us() - start > 500000) return "Wi-Fi ROM did not start";
        kernel_io_wait();
    }
    return 0;
}

/* BTIF as hal_btif_hw_init leaves it, then the wake pulse. */
static const char *btif_open(void) {
    wr(INFRACFG + IFR2_CLR, IFR_BTIF);
    delay_us(10);
    if (rd(INFRACFG + IFR2_STA) & IFR_BTIF) return "Wi-Fi control link clock off";
    wr(BTIF + BTIF_FAKELCR, 0);
    wr(BTIF + BTIF_HANDSHAKE, rd(BTIF + BTIF_HANDSHAKE) | 1);
    wr(BTIF + BTIF_FIFOCTRL, 0x6);
    wr(BTIF + BTIF_FIFOCTRL, 0);
    wr(BTIF + BTIF_TRI_LVL, 8 | 1u << 4);
    wr(BTIF + BTIF_DMA_EN, 1u << 2);
    wr(BTIF + BTIF_IER, 0);
    for (unsigned i = 0; i < 256 && (rd(BTIF + BTIF_LSR) & LSR_DR); ++i) (void)rd(BTIF + BTIF_DATA);
    wr(BTIF + BTIF_WAK, rd(BTIF + BTIF_WAK) & ~1u);
    delay_us(160);
    wr(BTIF + BTIF_WAK, rd(BTIF + BTIF_WAK) | 1u);
    return 0;
}

/* Bytes into BTIF's TX FIFO, 16 at a time once it is empty, pace_us before
 * each 16. The subsystem's ROM loses bytes that come faster: written as
 * hal_btif_send_data writes (16 bytes into the empty FIFO, then 8 more below
 * its threshold), the 27-byte patch configuration is answered only once more
 * bytes follow, and the patch body loses bytes. */
static bool btif_put(const uint8_t *p, unsigned n, unsigned pace_us) {
    for (unsigned i = 0; i < n;) {
        delay_us(pace_us);
        uint64_t start = time_us();
        while (!(rd(BTIF + BTIF_LSR) & LSR_TEMT))
            if (time_us() - start > 200000) return false;
        for (unsigned k = 0; k < 16 && i < n; ++k) wr(BTIF + BTIF_DATA, p[i++]);
    }
    return true;
}

/* STP: mandatory mode until the WMT setup switches to full mode, where each
 * frame carries a sequence number and an acknowledgement (the last sequence
 * received), a header sum and a CRC-16/ARC, and each data frame received is
 * acknowledged with a header-only frame (stp_core.c). */
static struct {
    bool full;
    unsigned txseq, txack, expected;
} stp;

/* The CRC with a byte more. */
static uint16_t crc16_arc(uint16_t crc, uint8_t byte) {
    crc ^= byte;
    for (unsigned b = 0; b < 8; ++b)
        crc = crc & 1 ? (uint16_t)(crc >> 1 ^ 0xa001) : (uint16_t)(crc >> 1);
    return crc;
}

static bool stp_send(const uint8_t *payload, unsigned n) {
    uint8_t frame[4 + 32 + 2] = {0x80, (uint8_t)(STP_WMT << 4), (uint8_t)n, 0};
    memcpy(frame + 4, payload, n);
    if (stp.full) {
        frame[0] = (uint8_t)(0x80 | stp.txseq << 3 | stp.txack);
        frame[3] = (uint8_t)(frame[0] + frame[1] + frame[2]);
        uint16_t crc = 0;
        for (unsigned i = 0; i < n; ++i) crc = crc16_arc(crc, payload[i]);
        put16(frame + 4 + n, crc);
        stp.txseq = (stp.txseq + 1) & 7;
    }
    return btif_put(frame, n + 6, PACE_US);
}

/* The next WMT frame's payload within timeout_ms (other frames skipped and,
 * in full mode, acknowledged): its length, 0 on timeout. BTIF holds only a
 * few bytes, so the kernel's loop gets no turn meanwhile. */
static unsigned stp_receive(uint8_t *out, unsigned capacity, unsigned timeout_ms) {
    unsigned at = 0, length = 0; /* the byte's place in the frame, and the payload's length */
    uint16_t crc = 0, frame_crc = 0;
    uint8_t head[4];
    uint64_t start = time_us();
    while (time_us() - start < (uint64_t)timeout_ms * 1000) {
        if (!(rd(BTIF + BTIF_LSR) & LSR_DR)) continue;
        uint8_t c = (uint8_t)rd(BTIF + BTIF_DATA);
        if (at < 4) {
            if (!at && (c & 0xc0) != 0x80) continue;
            head[at++] = c;
            if (at < 4) continue;
            length = (head[1] & 0xfu) << 8 | head[2];
            crc = 0;
            if (!length || (stp.full && (uint8_t)(head[0] + head[1] + head[2]) != c)) at = 0;
            continue;
        }
        unsigned n = at++ - 4;
        if (n < length) {
            if (n < capacity) out[n] = c;
            crc = crc16_arc(crc, c);
            continue;
        }
        if (n == length) {
            frame_crc = c;
            continue;
        }
        at = 0;
        if (stp.full) {
            if ((uint16_t)(frame_crc | c << 8) != crc) continue;
            unsigned seq = head[0] >> 3 & 7;
            if (seq == stp.expected) {
                stp.txack = seq;
                stp.expected = (stp.expected + 1) & 7;
            }
            uint8_t ack[4] = {(uint8_t)(0x80 | stp.txack), 0, 0, 0};
            ack[3] = ack[0];
            (void)btif_put(ack, sizeof(ack), 0);
        }
        if ((head[1] >> 4 & 7) == STP_WMT) return length < capacity ? length : capacity;
    }
    return 0;
}

/* Before each command, and the patch body, SETTLE_US after the ROM's last
 * answer: sent at once, the patch configuration is answered but leaves the
 * ROM out of patch mode, so the patch does not take and the WMT reset after
 * it goes unanswered. */
static void settle(void) { kernel_io_pause(SETTLE_US); }

/* A WMT command and its event, which must start with `expect`. */
static bool wmt(const uint8_t *command, unsigned n, const uint8_t *expect, unsigned m,
                unsigned timeout_ms) {
    uint8_t event[64];
    settle();
    if (!stp_send(command, n)) return false;
    unsigned got = stp_receive(event, sizeof(event), timeout_ms);
    return got >= m && !memcmp(event, expect, m);
}

#define WMT(command, expect, timeout_ms) \
    wmt(command, sizeof(command), expect, sizeof(expect), timeout_ms)

static const uint8_t query[] = {0x01, 0x04, 0x01, 0x00, 0x04},
                     queried[] = {0x02, 0x04, 0x06, 0x00, 0x00, 0x04};

/* The ROM patch by PDA (mtk_wcn_soc_pda_patch_dwn): the configuration with
 * the address wmt_launcher passes (the header's, without its low byte: the
 * patch count and sequence), then raw a 12-byte length header and the body,
 * paced. */
static const char *patch(void) {
    const struct runtime_file *f =
        runtime_file_find("/firmware/connsys/soc1_0_patch_mcu_1_1_hdr.bin");
    if (!f || f->size <= PATCH_HEADER) return "Wi-Fi ROM patch missing";
    const uint8_t *data = runtime_file_data(f);
    uint32_t size = f->size - PATCH_HEADER;
    uint8_t config[21] = {0x01, 0x01, 0x11, 0x00, 0x00, 0, data[25], data[26], data[27]};
    put32(config + 9, size);
    config[17] = 0x2f;
    config[18] = 0x02;
    config[19] = 0x02;
    static const uint8_t accepted[] = {0x02, 0x01, 0x01, 0x00, 0x00};
    if (!WMT(config, accepted, 1000)) return "Wi-Fi ROM patch refused";
    settle();
    uint8_t head[12] = {0};
    put32(head, size + 12);
    if (!btif_put(head, sizeof(head), PACE_US) || !btif_put(data + PATCH_HEADER, size, PACE_US))
        return "Wi-Fi ROM patch stalled";
    return 0;
}

/* After the patch, mtk_wcn_soc_sw_init: WMT reset, STP full mode, chip ID,
 * the radio chip's ID, RF calibration. */
static const char *setup(void) {
    static const uint8_t reset[] = {0x01, 0x07, 0x01, 0x00, 0x04},
                         reset_done[] = {0x02, 0x07, 0x01, 0x00, 0x00};
    static const uint8_t set_stp[] = {0x01, 0x04, 0x05, 0x00, 0x03, 0xdb, 0x0e, 0x68, 0x01},
                         stp_set[] = {0x02, 0x04, 0x02, 0x00, 0x00, 0x03},
                         full_mode[] = {0x02, 0x04, 0x06, 0x00, 0x00, 0x04, 0xdb, 0x0e, 0x68, 0x01};
    static const uint8_t chip_id[] = {0x01, 0x02, 0x05, 0x00, 0x11, 0x65, 0x67, 0x00, 0x00},
                         chip_id_set[] = {0x02, 0x02, 0x01, 0x00, 0x00};
    static const uint8_t adie[] = {0x01, 0x02, 0x01, 0x00, 0x12},
                         adie_found[] = {0x02, 0x02, 0x05, 0x00, 0x00};
    static const uint8_t calibrate[] = {0x01, 0x14, 0x01, 0x00, 0x01}, calibrated[] = {0x02, 0x14};
    if (!WMT(reset, reset_done, 2000)) return "Wi-Fi reset failed";
    if (!WMT(query, queried, 500) || !WMT(set_stp, stp_set, 500))
        return "Wi-Fi control link setup failed";
    stp.full = true;
    stp.txseq = stp.expected = 0;
    stp.txack = 7;
    if (!WMT(query, full_mode, 500)) return "Wi-Fi control link mode failed";
    if (!WMT(chip_id, chip_id_set, 500)) return "Wi-Fi chip ID refused";
    if (!WMT(adie, adie_found, 500)) return "Wi-Fi radio chip missing";
    uint8_t event[64];
    settle();
    if (!stp_send(calibrate, sizeof(calibrate))) return "Wi-Fi calibration not sent";
    unsigned got = stp_receive(event, sizeof(event), 3000);
    if (got < 5 || memcmp(event, calibrated, sizeof(calibrated)) || event[4])
        return "Wi-Fi calibration failed";
    return 0;
}

/* Bus protection on for these bits, within 10 ms. */
static void protect(uint32_t set, uint32_t status, uint32_t bits) {
    wr(INFRACFG + set, bits);
    uint64_t start = time_us();
    while ((rd(INFRACFG + status) & bits) != bits && time_us() - start <= 10000) { }
}

/* Off, supplies included, as MediaTek's WMT driver resets the whole chip. */
void gta7lite_connsys_stop(void) {
    if (!powered) return;
    powered = false;
    wr(TOPRGU_SWSYSRST, rd(TOPRGU_SWSYSRST) | CONN_CPU_RESET | RGU_KEY);
    protect(PROTECTEN_SET, PROTECTEN_STA1, 1u << 13);
    protect(PROTECTEN_1_SET, PROTECTEN_STA1_1, 1u << 18);
    protect(PROTECTEN_SET, PROTECTEN_STA1, (1u << 14) | (1u << 16));
    wr(SPM + POWERON_CONFIG_EN, (0xb16u << 16) | 1);
    wr(SPM + CONN_PWR_CON, rd(SPM + CONN_PWR_CON) | PWR_ISO);
    wr(SPM + CONN_PWR_CON, rd(SPM + CONN_PWR_CON) | PWR_CLK_DIS);
    wr(SPM + CONN_PWR_CON, rd(SPM + CONN_PWR_CON) & ~PWR_RST_B);
    wr(SPM + CONN_PWR_CON, rd(SPM + CONN_PWR_CON) & ~PWR_ON);
    wr(SPM + CONN_PWR_CON, rd(SPM + CONN_PWR_CON) & ~PWR_ON_2ND);
    uint64_t start = time_us();
    while (((rd(SPM + PWR_STATUS) & CONN_STA) || (rd(SPM + PWR_STATUS_2ND) & CONN_STA)) &&
           time_us() - start <= 20000) { }
    gta7lite_connsys_supplies_off();
}

const char *gta7lite_connsys_start(void) {
    stp.full = false;
    const char *error = power_on();
    if (!error) error = btif_open();
    if (!error && !WMT(query, queried, 500)) error = "Wi-Fi control link silent";
    if (!error) error = patch();
    if (!error) error = setup();
    if (error) gta7lite_connsys_stop();
    return error;
}
