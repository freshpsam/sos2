/* DXE, the DMA engine of the radio's frames: two rings to it, of a buffer
 * descriptor and the frame each, and two from it. */
#include "wcn.h"
#include "wlan_wire.h"
#include "process/kernel_io.h"
#include "qcom/io.h"
#include "wifi/device.h"
#include "wire.h"

/* Stock Pronto WDI_TxBdType includes the CSU word and completion token. */
enum { RING = 8, PACKET = 3872, TX_BD_SIZE = 48 };

struct descriptor {
    uint32_t control, length, source, destination, next, source_high, destination_high, next_high;
};
_Static_assert(sizeof(struct descriptor) == sizeof(struct wcn36xx_dxe_desc),
               "DXE wire descriptor");
_Static_assert(sizeof(struct wcn36xx_tx_bd) + 8 == TX_BD_SIZE,
               "Pronto TX descriptor prefix and extension");

/* Pronto's reset is CCU bit 2, not the Riva CSR reset. Its CSR enable value
 * is H2H_SYNC | ECTR | ENABLE; see the stock DXE sources in docs/redmi2.md. */
enum {
    DXE = 0x0a202000,
    CCU = 0x0a204000,
    CCU_RESET = CCU + 0x10,
    DXE_RESET = 4,
    DXE_ENABLE = 0xa001,
    /* A channel's registers. */
    CTRL = 0,
    STATUS = 4,
    SOURCE = 0x0c,
    DESTINATION = 0x14,
    NEXT = 0x1c,
};

/* Low- and high-priority sending, then receiving: the hardware's channel, its
 * start value, a descriptor's, and the work queue at the engine's other end. */
static const struct {
    unsigned number;
    uint32_t start, control, queue;
} channels[] = {
    {0, WCN36XX_DXE_CH_DEFAULT_CTL_TX_L, WCN36XX_DXE_CTRL_TX_L, 0x17},
    {4, WCN36XX_DXE_CH_DEFAULT_CTL_TX_H, WCN36XX_DXE_CTRL_TX_H, 0x17},
    {1, WCN36XX_DXE_CH_DEFAULT_CTL_RX_L, WCN36XX_DXE_CTRL_RX_L, 0xb},
    {3, WCN36XX_DXE_CH_DEFAULT_CTL_RX_H, WCN36XX_DXE_CTRL_RX_H, 4},
};

static struct {
    struct descriptor descriptors[4][RING * 2];
    unsigned char tx_bd[2][RING][TX_BD_SIZE];
    unsigned char buffers[4][RING][PACKET];
} dma __attribute__((aligned(64)));

static struct {
    unsigned producer[2], consumer[4], pending[2];
    uint64_t sent_at[2][RING];
    bool active;
} dxe;

static uintptr_t reg(unsigned c, unsigned offset) {
    return DXE + 0x400 + channels[c].number * 64 + offset;
}

static uint32_t address(const void *p) { return (uint32_t)(uintptr_t)p; }

static unsigned ring_size(unsigned c) { return c < 2 ? RING * 2 : RING; }

static bool owned(struct descriptor *p) { /* by the device */
    return shared_get((volatile unsigned char *)&p->control) & 1;
}

void wcn_dxe_stop(void) {
    if (!dxe.active) return;
    write32(DXE + WCN36XX_DXE_INT_MASK_REG, 0);
    update32(CCU_RESET, DXE_RESET, DXE_RESET);
    dxe.active = false;
    /* The DMA arena is never repurposed: a reset write alone does not prove
     * the bus master has stopped. Another start comes after the secure
     * firmware has stopped the whole subsystem. */
}

static bool stopped(void) {
    wcn_dxe_stop();
    return false;
}

bool wcn_dxe_start(void) {
    memset(&dxe, 0, sizeof(dxe));
    dxe.active = true;
    write32(DXE + WCN36XX_DXE_INT_MASK_REG, 0);
    uint32_t reset = read32(CCU_RESET);
    write32(CCU_RESET, reset | DXE_RESET);
    memset(&dma, 0, sizeof(dma));
    write32(CCU_RESET, reset & ~DXE_RESET);
    /* The stock driver retries the master enable for up to 30 x 1 ms. Yield
     * to the desktop between attempts; never install rings without an ACK. */
    for (unsigned attempt = 0;; ++attempt) {
        if (attempt == 30) return stopped();
        write32(DXE, DXE_ENABLE);
        if (read32(DXE) & 1) break;
        kernel_io_pause(1000);
    }
    write32(CCU + WCN36XX_CCU_DXE_INT_SELECT_PRONTO,
            ((1u << 3 | 1u << 1) << 16) | (1u << 0 | 1u << 4));
    for (unsigned c = 0; c < 4; ++c) {
        bool send = c < 2;
        unsigned n = ring_size(c);
        for (unsigned i = 0; i < n; ++i) {
            struct descriptor *p = &dma.descriptors[c][i];
            p->next = address(&dma.descriptors[c][(i + 1) % n]);
            if (!send) p->source = channels[c].queue;
            p->destination = send ? channels[c].queue : address(dma.buffers[c][i]);
            p->control = channels[c].control;
        }
        write32(reg(c, NEXT), address(dma.descriptors[c]));
        if (send) write32(reg(c, DESTINATION), channels[c].queue);
        else {
            write32(reg(c, SOURCE), channels[c].queue);
            write32(reg(c, DESTINATION), dma.descriptors[c][0].next);
            write32(reg(c, CTRL), channels[c].start);
        }
    }
    return true;
}

/* The device's buffer descriptors are big-endian words. */
static void swap_words(unsigned char *p, unsigned size) {
    for (; size; size -= 4, p += 4) put32(p, __builtin_bswap32(le32(p)));
}

bool wcn_dxe_send(const void *frame, unsigned length, const struct wcn_tx_info *info,
                  uint64_t now) {
    if (!dxe.active || length < 24 || length > PACKET - 128 || info->station == 255 ||
        info->signature > 7)
        return false;
    const unsigned char *bytes = frame;
    bool eapol = info->data && length >= 32 && (le16(bytes) & 0x03fc) == 0x0108 &&
                 !memcmp(bytes + 24, "\xaa\xaa\3\0\0\0\x88\x8e", 8);
    /* WDTS_TxPacket reserves the high-priority channel for EAPOL as well as
     * management. A full data ring must not prevent authentication/rekey. */
    unsigned c = info->data && !eapol ? 0 : 1, slot = dxe.producer[c];
    if (dxe.pending[c] == RING) return false;
    struct descriptor *bd = &dma.descriptors[c][slot * 2], *packet = bd + 1;
    if (owned(bd) | owned(packet)) return stopped();
    struct wcn36xx_tx_bd header = {0};
    /* Stock's VSTA build routes EAPOL and virtual station IDs through
     * firmware (WQ5), before DPU/BTQM. Ordinary hardware stations use WQ25. */
    header.dpu_rf = eapol || (info->station >= 16 && info->station < 41) ? 5 : 25;
    header.dpu_ne = !info->encrypt;
    header.sta_index = info->station;
    header.dpu_desc_idx = info->dpu;
    header.dpu_sign = info->signature;
    header.rmf = !info->data && info->encrypt;
    /* This station does not negotiate WMM and sends non-QoS data. Stock's
     * WDI_FillTxBd selects BTQM_QUEUE_TX_nQOS (8) for that peer, not TID 0's
     * QoS queue. The low-priority DMA channel is separate from this queue. */
    header.bd_rate = info->data ? 0 : 2;
    header.queue_id = info->data ? 8 : 9;
    /* Share the radio's non-QoS sequence counter with firmware-generated
     * frames, as WDI_FillTxBd does for both data and management traffic. */
    header.pdu.bd_ssn = WCN36XX_TXBD_SSN_FILL_DPU_NON_QOS;
    header.pdu.mpdu_header_off = TX_BD_SIZE;
    header.pdu.mpdu_header_len = 24;
    header.pdu.mpdu_data_off = TX_BD_SIZE + 24;
    header.pdu.mpdu_len = length;
    header.pdu.tid = info->data ? 0 : 7;
    header.tx_bd_sign = 0xbdbdbdbd;
    if (bytes[4] & 1) {
        header.ub = 1;
        header.ack_policy = 1;
        if (!info->data) header.queue_id = 10;
    }
    /* CSU offload and enhanced token completion are not negotiated. Include
     * their zero words anyway: stock uses sizeof(WDI_TxBdType), not the
     * obsolete 40-byte WLANHAL_TX_BD_HEADER_SIZE constant. */
    memset(dma.tx_bd[c][slot], 0, TX_BD_SIZE);
    swap_words((unsigned char *)&header, sizeof(header));
    memcpy(dma.tx_bd[c][slot], &header, sizeof(header));
    memcpy(dma.buffers[c][slot], frame, length);
    bd->source = address(dma.tx_bd[c][slot]);
    bd->length = TX_BD_SIZE;
    packet->source = address(dma.buffers[c][slot]);
    packet->length = length;
    dxe.sent_at[c][slot] = now;
    dxe.producer[c] = (slot + 1) % RING;
    ++dxe.pending[c];
    barrier();
    packet->control = channels[c].control | 1 | 8;
    barrier();
    bd->control = (channels[c].control & ~(1u << 17)) | 1;
    write32(reg(c, CTRL), channels[c].start);
    return true;
}

static bool intact(unsigned c, unsigned i) {
    struct descriptor *p = &dma.descriptors[c][i];
    return !p->source_high && !p->destination_high && !p->next_high &&
           p->next == address(&dma.descriptors[c][(i + 1) % ring_size(c)]) &&
           (c < 2 ? p->destination == channels[c].queue
                  : p->source == channels[c].queue && p->destination == address(dma.buffers[c][i]));
}

bool wcn_dxe_drained(void) { return dxe.active && !dxe.pending[0] && !dxe.pending[1]; }

static void receive(const unsigned char *bytes) {
    struct wcn36xx_rx_bd bd;
    memcpy(&bd, bytes, sizeof(bd));
    swap_words((unsigned char *)&bd, sizeof(bd));
    unsigned offset = bd.pdu.mpdu_header_off, length = bd.pdu.mpdu_len,
             header = bd.pdu.mpdu_header_len, data = bd.pdu.mpdu_data_off;
    if (bd.ft || bd.asf || bd.aef || offset < sizeof(bd) || offset > PACKET || length < 24 ||
        length > PACKET - offset || header < 24 || header > length || data < offset + header ||
        data > offset + length)
        return;
    /* WDTS_RxPacket preserves the entire MPDU, including any gap before
     * data_off. Stock's TL translation then skips that gap using data_off -
     * header_off. Preserve that offset for our station parser too;
     * header_len alone cannot locate LLC. */
    struct wifi_rx_status status = {.decrypted = !bd.dpu_ne,
                                    .management = bd.rmf,
                                    .key_index = bd.rx_key_id,
                                    .data_offset = data - offset};
    wifi_device_receive(bytes + offset, length, &status);
}

bool wcn_dxe_poll(uint64_t now) {
    if (!dxe.active) return false;
    for (unsigned c = 0; c < 4; ++c) {
        if (read32(reg(c, STATUS)) & WCN36XX_CH_STAT_INT_ERR_MASK) return stopped();
        for (unsigned budget = 0; budget < RING; ++budget) {
            unsigned slot = dxe.consumer[c], index = c < 2 ? slot * 2 : slot;
            struct descriptor *p = &dma.descriptors[c][index];
            if (!intact(c, index) || (c < 2 && !intact(c, index + 1))) return stopped();
            if (c < 2) {
                if (!dxe.pending[c]) break;
                if (owned(p) | owned(p + 1)) {
                    if (now - dxe.sent_at[c][slot] >= 2000000) return stopped();
                    break;
                }
                --dxe.pending[c];
            } else {
                if (owned(p)) break;
                receive(dma.buffers[c][slot]);
                if (!dxe.active) return false; /* An answer found its ring corrupt. */
                /* Clear stale bytes before returning ownership to the device. */
                memset(dma.buffers[c][slot], 0, PACKET);
                p->length = 0;
                barrier();
                p->control = channels[c].control;
                barrier();
            }
            dxe.consumer[c] = (slot + 1) % RING;
        }
        uint32_t bit = 1u << channels[c].number;
        if (c >= 2) write32(DXE + WCN36XX_DXE_ENCH_ADDR, bit);
        write32(DXE + WCN36XX_DXE_0_INT_CLR, bit);
        write32(DXE + WCN36XX_DXE_0_INT_ED_CLR, bit);
        write32(DXE + WCN36XX_DXE_0_INT_DONE_CLR, bit);
    }
    return true;
}
