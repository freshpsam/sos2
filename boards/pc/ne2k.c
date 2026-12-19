#include "pc.h"
#include "net_device.h"
#include "platform.h"

/* An NE2000-compatible card with the RTL8029's PCI ID (10ec:8029), as
 * QEMU's ne2k_pci and the v86 emulator offer it, as the network stack's
 * device, polled: its DP8390 core reset, the station address PROM read
 * (each byte twice), then its 16 KiB of buffer from page 0x40: six pages for
 * the frame being sent, the rest the receive ring. Frames move through the
 * data port by remote DMA, word-wide, 32 bits at a time, which also wraps
 * the ring for a frame that crosses its end. Emulated cards drop what a
 * full ring cannot take, so there is no overflow recovery. Interrupts stay
 * masked: the interrupt status's received bit says when to read the ring.
 * https://www.ti.com/lit/ds/symlink/dp8390d.pdf (DP8390D: 7, the registers;
 * 11, the receive buffer ring; 13, remote DMA) */
enum {
    CR = 0x00,
    PSTART = 0x01,
    PSTOP = 0x02,
    BNRY = 0x03,
    TPSR = 0x04,
    TBCR0 = 0x05,
    TBCR1 = 0x06,
    ISR = 0x07,
    RSAR0 = 0x08,
    RSAR1 = 0x09,
    RBCR0 = 0x0a,
    RBCR1 = 0x0b,
    RCR = 0x0c,
    TCR = 0x0d,
    DCR = 0x0e,
    IMR = 0x0f,
    DATA = 0x10,
    RESET = 0x1f,
    PAR0 = 0x01, /* page 1 */
    CURR = 0x07,
    MAR0 = 0x08,
    CR_STOP = 0x01,
    CR_START = 0x02,
    CR_TRANSMIT = 0x04,
    CR_READ = 0x08,
    CR_WRITE = 0x10,
    CR_NO_DMA = 0x20,
    CR_PAGE1 = 0x40,
    ISR_RECEIVED = 0x01,
    ISR_DMA_DONE = 0x40,
    ISR_RESET = 0x80,
    RSR_RECEIVED = 0x01,
    RCR_BROADCAST = 0x04,
    RCR_MONITOR = 0x20,
    TCR_LOOPBACK = 0x02,
    DCR_WORDS = 0x49, /* word-wide, normal mode, FIFO threshold 8 bytes */
    TX_PAGE = 0x40,
    RX_FIRST = 0x46,
    RX_END = 0x80,
    FRAME_MIN = 60
};

static struct net_device *net;
static uint16_t io;
static uint8_t next;          /* the ring's next page to read */
static bool running, backlog; /* backlog: frames left past a poll's budget */
static uint32_t frame[(NET_FRAME_MAX + 4) / 4 + 1];

static void out(unsigned reg, uint8_t value) { x86_outb((uint16_t)(io + reg), value); }

static uint8_t in(unsigned reg) { return x86_inb((uint16_t)(io + reg)); }

/* Remote DMA set up for length bytes (rounded up to whole dwords) at
 * address in the card's memory. */
static unsigned remote(uint16_t address, unsigned length, uint8_t direction) {
    unsigned dwords = (length + 3) / 4;
    out(RBCR0, (uint8_t)(dwords * 4));
    out(RBCR1, (uint8_t)(dwords * 4 >> 8));
    out(RSAR0, (uint8_t)address);
    out(RSAR1, (uint8_t)(address >> 8));
    out(CR, direction | CR_START);
    return dwords;
}

/* A read ends with its last dword taken from the data port. */
static void read_memory(uint16_t address, void *data, unsigned length) {
    x86_insl((uint16_t)(io + DATA), data, remote(address, length, CR_READ));
}

static bool online(void) { return running; }

static bool link(void) { return running; }

/* The ring as far as the card had written it when the received bit was
 * cleared: a frame after that sets the bit again. */
static void poll(void (*receive)(const void *, unsigned)) {
    if (!running || (!backlog && !(in(ISR)&ISR_RECEIVED))) return;
    out(ISR, ISR_RECEIVED);
    out(CR, CR_PAGE1 | CR_NO_DMA | CR_START);
    uint8_t current = in(CURR);
    out(CR, CR_NO_DMA | CR_START);
    for (unsigned budget = 32; next != current && budget; --budget) {
        uint8_t header[4];
        read_memory((uint16_t)(next << 8), header, sizeof(header));
        unsigned length = header[2] | (unsigned)header[3] << 8;
        if (header[1] < RX_FIRST || header[1] >= RX_END || length < 4 + 14) {
            /* A header the card never wrote: start again at its page. */
            next = current;
        } else {
            length -= 4;
            if (length > NET_FRAME_MAX) length = NET_FRAME_MAX;
            if (header[0] & RSR_RECEIVED) {
                read_memory((uint16_t)((next << 8) + 4), frame, length);
                receive(frame, length);
                ++net->rx_packets;
            }
            next = header[1];
        }
        out(BNRY, next == RX_FIRST ? RX_END - 1 : next - 1);
    }
    backlog = next != current;
}

static bool send(const void *data, unsigned length) {
    if (!running || !length || length > NET_FRAME_MAX) return false;
    /* The frame before this one is still going out. */
    for (uint64_t deadline = time_us() + 2000; in(CR)&CR_TRANSMIT;)
        if (time_us() > deadline) return false;
    memcpy(frame, data, length);
    unsigned sent = length < FRAME_MIN ? FRAME_MIN : length;
    memset((uint8_t *)frame + length, 0, (sent + 3) / 4 * 4 - length);
    out(ISR, ISR_DMA_DONE);
    x86_outsl((uint16_t)(io + DATA), frame, remote(TX_PAGE << 8, sent, CR_WRITE));
    for (uint64_t deadline = time_us() + 10000; !(in(ISR)&ISR_DMA_DONE);)
        if (time_us() > deadline) return false;
    out(TPSR, TX_PAGE);
    out(TBCR0, (uint8_t)sent);
    out(TBCR1, (uint8_t)(sent >> 8));
    out(CR, CR_NO_DMA | CR_TRANSMIT | CR_START);
    ++net->tx_packets;
    return true;
}

static void stop(void) {
    if (!running) return;
    out(CR, CR_NO_DMA | CR_STOP);
    running = false;
}

bool ne2k_init(const struct platform_devices *devices, struct net_device *device) {
    (void)devices;
    net = device;
    *device = (struct net_device){
        .online = online, .link = link, .poll = poll, .send = send, .stop = stop};
    running = backlog = false;
    const struct pci_function *card = 0;
    for (unsigned i = 0; !card; ++i) {
        const struct pci_function *f = pci_find(0x020000, 0xffff00, i);
        if (!f) return false;
        if (f->vendor == 0x10ec && f->id == 0x8029) card = f;
    }
    if (!pci_io(card, 0, &io)) return false;
    out(RESET, in(RESET));
    for (uint64_t deadline = time_us() + 10000; !(in(ISR)&ISR_RESET);)
        if (time_us() > deadline) return false;
    out(CR, CR_NO_DMA | CR_STOP);
    out(DCR, DCR_WORDS);
    out(RBCR0, 0);
    out(RBCR1, 0);
    out(IMR, 0);
    out(ISR, 0xff);
    out(RCR, RCR_MONITOR);
    out(TCR, TCR_LOOPBACK);
    uint8_t prom[32];
    read_memory(0, prom, sizeof(prom));
    bool zero = true;
    for (unsigned i = 0; i < 6; ++i) {
        device->mac[i] = prom[2 * i];
        zero &= !device->mac[i];
    }
    if (zero || (device->mac[0] & 1)) return false;
    out(CR, CR_NO_DMA | CR_STOP);
    out(PSTART, RX_FIRST);
    out(PSTOP, RX_END);
    out(BNRY, RX_END - 1);
    out(CR, CR_PAGE1 | CR_NO_DMA | CR_STOP);
    for (unsigned i = 0; i < 6; ++i) out(PAR0 + i, device->mac[i]);
    for (unsigned i = 0; i < 8; ++i) out(MAR0 + i, 0);
    out(CURR, RX_FIRST);
    next = RX_FIRST;
    out(CR, CR_NO_DMA | CR_START);
    out(ISR, 0xff);
    out(TCR, 0);
    out(RCR, RCR_BROADCAST);
    running = true;
    return true;
}
