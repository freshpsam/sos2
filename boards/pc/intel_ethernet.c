#include "pc.h"
#include "net/net_device.h"
#include "platform.h"

/* Intel's Ethernet controllers, the network stack's device
 * (kernel/net/net_device.h), polled with interrupts masked: one receive and one
 * transmit queue with 2 KiB buffers in BSS, the CRC stripped from received
 * frames and transmissions copied in. The PHY autonegotiates by itself.
 * - The I225 and I226 (2.5 Gb/s, Linux's igc), on many PCs since 2020, and
 *   the 82576 (igb), whose registers they keep and which QEMU emulates:
 *   queues of advanced descriptors. The port reset (CTRL.RST) has the NVM
 *   load the MAC address into the first receive address; the internal PHY,
 *   reached under the semaphore the NIC's firmware shares on the I225, is
 *   powered up and autonegotiates, since an operating system shutting down
 *   (Linux's igc) may have powered it down.
 * - The 82574L (e1000e), QEMU's PC network card: legacy descriptors, and the
 *   MAC address from the EEPROM where the reset did not load it.
 * https://www.intel.com/content/www/us/en/content-details/621524 (I225/I226
 * datasheet: 8, the registers; 7.1 and 7.2, receive and transmit; Linux's
 * drivers/net/ethernet/intel/igc for the order of the start)
 * https://www.intel.com/content/www/us/en/content-details/333865 (82576)
 * https://www.intel.com/content/www/us/en/content-details/333016 (82574) */
enum {
    CTRL = 0x0000,
    STATUS = 0x0008,
    EECD = 0x0010,
    EERD = 0x0014,
    CTRL_EXT = 0x0018,
    MDIC = 0x0020,
    ICR = 0x00c0,
    IMC = 0x00d8, /* the 82576's and 82574L's */
    RCTL = 0x0100,
    TCTL = 0x0400,
    TIPG = 0x0410,
    IMC_I225 = 0x150c,
    EIMC = 0x1528,
    SWSM = 0x5b50,
    SW_FW_SYNC = 0x5b5c,
    MTA = 0x5200,
    RAL = 0x5400,
    RAH = 0x5404,
    /* The queues' registers, and a queue's own. */
    RX_QUEUE = 0xc000,
    TX_QUEUE = 0xe000,
    RX_QUEUE_82574 = 0x2800,
    TX_QUEUE_82574 = 0x3800,
    BASE_LOW = 0x00,
    BASE_HIGH = 0x04,
    LENGTH = 0x08,
    SRRCTL = 0x0c,
    HEAD = 0x10,
    TAIL = 0x18,
    QUEUE_CONTROL = 0x28,
    CTRL_MASTER_DISABLE = 1 << 2,
    CTRL_ASDE = 1 << 5,
    CTRL_SLU = 1 << 6,
    CTRL_FRCSPD = 1 << 11,
    CTRL_FRCDPX = 1 << 12,
    /* The port reset, which Linux's igc uses on the I225 too: its device
     * reset (bit 29) leaves some values at non-defaults and interrupts the
     * NIC's firmware. */
    CTRL_RST = 1 << 26,
    STATUS_LU = 1 << 1,
    STATUS_MASTER_ENABLE = 1 << 19,
    EECD_AUTO_RD = 1 << 9,
    CTRL_EXT_DRV_LOAD = 1 << 28,
    RCTL_EN = 1 << 1,
    RCTL_BAM = 1 << 15,
    RCTL_SECRC = 1 << 26,
    TCTL_EN = 1 << 1,
    TCTL_PSP = 1 << 3,
    TCTL_RTLC = 1 << 24,
    /* One 2 KiB buffer a packet, advanced one-buffer descriptors, and a
     * full ring dropping what arrives rather than holding the port. */
    SRRCTL_SETUP = 2 | 1 << 25 | 1u << 31,
    QUEUE_ENABLE = 1 << 25,
    /* MDIC: the internal PHY at address 1. */
    MDIC_PHY = 1 << 21,
    MDIC_WRITE = 1 << 26,
    MDIC_READ = 2 << 26,
    MDIC_READY = 1 << 28,
    MDIC_ERROR = 1 << 30,
    /* SWSM's semaphore bits, then SW_FW_SYNC's: the PHY's for software,
     * and for the NIC's firmware. */
    SWSM_SMBI = 1 << 0,
    SWSM_SWESMBI = 1 << 1,
    SYNC_PHY = 1 << 1,
    SYNC_PHY_FIRMWARE = 1 << 17,
    PHY_CONTROL = 0,
    PHY_RESTART_AUTONEG = 1 << 9,
    PHY_POWER_DOWN = 1 << 11,
    PHY_AUTONEG = 1 << 12,
    DONE = 1 << 0,
    RX_EOP = 1 << 1,
    RX_ERROR = 1u << 31, /* RXE: a CRC, symbol or size error */
    RX_ERROR_LEGACY = 0xff << 8,
    /* End of packet, the CRC inserted, status reported; an advanced data
     * descriptor's type and extended form. */
    TX_COMMAND = 1 << 24 | 1 << 25 | 1 << 27,
    TX_ADVANCED = 3 << 20 | 1 << 29,
};

#define RING   64
#define BUFFER 2048

/* Both forms: receive descriptors come back with the length in the low half
 * of a word, and the status in the word before it (advanced) or after it
 * (legacy); transmit ones with their done bit in the last. */
struct descriptor {
    uint64_t buffer;
    uint32_t low, high;
};

static struct descriptor rx[RING] __attribute__((aligned(128)));
static struct descriptor tx[RING] __attribute__((aligned(128)));
static uint8_t rx_buffers[RING][BUFFER] __attribute__((aligned(BUFFER)));
static uint8_t tx_buffers[RING][BUFFER] __attribute__((aligned(BUFFER)));
static const struct pci_function *cards[2], *card; /* The 82574L second */
static uintptr_t registers;
static unsigned rx_queue, tx_queue, rx_next, tx_tail, tx_clean;
static bool running, i225, legacy, rx_skip;

static uint32_t read(unsigned offset) { return mmio_read32(registers + offset); }

static void write(unsigned offset, uint32_t value) { mmio_write32(registers + offset, value); }

static const uint16_t i225_ids[] = {0x15f2, 0x15f3, 0x15f7, 0x15f8, 0x15fd, 0x0d9f, 0x3100, 0x3101,
                                    0x3102, 0x5502, 0x5503, 0x125b, 0x125c, 0x125d, 0x125e, 0x125f};

static bool i225_family(const struct pci_function *f) {
    for (unsigned i = 0; i < sizeof(i225_ids) / sizeof(i225_ids[0]); ++i)
        if (f->id == i225_ids[i]) return true;
    return false;
}

void intel_ethernet_probe(struct platform_devices *d) {
    struct pci_function *f;
    cards[0] = cards[1] = 0;
    for (unsigned i = 0; (f = pci_find(0x020000, 0xffff00, i)); ++i) {
        bool old = f->id == 0x10d3;
        if (f->vendor == 0x8086 && (old || f->id == 0x10c9 || i225_family(f)) && !cards[old] &&
            f->bar_size[0] >= (old ? 0x5408 : 0xe02c) && pci_map(d, f, 0))
            cards[old] = f;
    }
}

static bool online(void) { return running; }

static bool link(void) {
    static bool was_up;
    uint32_t status = running ? read(STATUS) : 0;
    bool up = status & STATUS_LU;
    if (up != was_up) pc_log("network: link %s (status %08x)", up ? "up" : "down", status);
    was_up = up;
    return up;
}

static bool failed(const char *why) {
    pc_log("network: %04x: %s", card->id, why);
    return false;
}

static void rx_arm(unsigned i) { rx[i] = (struct descriptor){(uintptr_t)rx_buffers[i], 0, 0}; }

static void poll(void (*receive)(const void *, unsigned)) {
    if (!running) return;
    for (unsigned budget = 0; budget < 32; ++budget) {
        const volatile struct descriptor *d = &rx[rx_next];
        uint32_t status = legacy ? d->high : d->low;
        if (!(status & DONE)) break;
        barrier();
        unsigned length = (uint16_t)(legacy ? d->low : d->high);
        if (!(status & RX_EOP)) {
            rx_skip = true;
        } else if (rx_skip) {
            rx_skip = false;
        } else if (!(status & (legacy ? RX_ERROR_LEGACY : RX_ERROR)) && length >= 14 &&
                   length <= NET_FRAME_MAX) {
            receive(rx_buffers[rx_next], length);
        }
        rx_arm(rx_next);
        barrier();
        write(rx_queue + TAIL, rx_next);
        rx_next = (rx_next + 1) % RING;
    }
}

static bool send(const void *frame, unsigned length) {
    if (!running || !length || length > NET_FRAME_MAX) return false;
    /* Reclaim descriptors only once hardware writes back their done bit; the
     * head advances on descriptor prefetch before PCIe DMA reads tx_buffers. */
    while (tx_clean != tx_tail &&
           (((const volatile struct descriptor *)&tx[tx_clean])->high & DONE))
        tx_clean = (tx_clean + 1) % RING;
    barrier();
    unsigned next = (tx_tail + 1) % RING;
    if (next == tx_clean) return false;
    memcpy(tx_buffers[tx_tail], frame, length);
    tx[tx_tail] = (struct descriptor){(uintptr_t)tx_buffers[tx_tail],
                                      TX_COMMAND | (legacy ? 0 : TX_ADVANCED) | length,
                                      legacy ? 0 : length << 14};
    barrier();
    tx_tail = next;
    write(tx_queue + TAIL, tx_tail);
    return true;
}

static void stop(void) {
    if (!running) return;
    write(RCTL, 0);
    write(TCTL, legacy ? 0 : TCTL_PSP);
    running = false;
}

static bool waited(unsigned offset, uint32_t mask, uint32_t value, uint32_t timeout_us) {
    return wait_until((read(offset) & mask) == value, timeout_us);
}

/* A PHY register through MDIC. */
static bool phy(unsigned reg, uint32_t operation, uint16_t *value) {
    write(MDIC, (operation == MDIC_WRITE ? *value : 0) | reg << 16 | MDIC_PHY | operation);
    uint32_t mdic = 0;
    if (!wait_until((mdic = read(MDIC)) & MDIC_READY, 100000)) return false;
    if (mdic & MDIC_ERROR) return false;
    if (operation == MDIC_READ) *value = (uint16_t)mdic;
    return true;
}

static void semaphore_release(void) {
    write(SWSM, read(SWSM) & ~(uint32_t)(SWSM_SMBI | SWSM_SWESMBI));
}

/* The hardware semaphore that guards SW_FW_SYNC (Linux's
 * igc_get_hw_semaphore_i225): SMBI, which reading takes when free, then
 * SWESMBI, taken when it reads back set. One left held is cleared once. */
static bool semaphore(void) {
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        if (waited(SWSM, SWSM_SMBI, 0, 10000)) {
            write(SWSM, read(SWSM) | SWSM_SWESMBI);
            if (waited(SWSM, SWSM_SWESMBI, SWSM_SWESMBI, 10000)) return true;
        }
        semaphore_release();
    }
    return false;
}

/* The PHY taken from the NIC's firmware, as Linux's igc does for every PHY
 * access on the I225 (igc_acquire_swfw_sync_i225): up to a second while
 * the firmware holds it. */
static bool phy_acquire(void) {
    for (unsigned attempt = 0; attempt < 200; ++attempt) {
        if (!semaphore()) return false;
        uint32_t sync = read(SW_FW_SYNC);
        if (!(sync & (SYNC_PHY | SYNC_PHY_FIRMWARE))) {
            write(SW_FW_SYNC, sync | SYNC_PHY);
            semaphore_release();
            return true;
        }
        semaphore_release();
        delay_us(5000);
    }
    return false;
}

static void phy_release(void) {
    if (!semaphore()) return;
    write(SW_FW_SYNC, read(SW_FW_SYNC) & ~(uint32_t)SYNC_PHY);
    semaphore_release();
}

/* The PHY powered up and its autonegotiation started again, as Linux's
 * igc_copper_link_autoneg does after every reset: the link comes up a few
 * seconds later. On the I225 under the PHY's semaphore; when that never
 * comes free, the accesses go ahead as before Linux took it (and the log
 * says so). */
static void phy_up(void) {
    bool held = i225 && phy_acquire();
    if (i225 && !held)
        pc_log("network: the PHY semaphore stayed taken (SW_FW_SYNC %08x)", read(SW_FW_SYNC));
    uint16_t control, was;
    if (!phy(PHY_CONTROL, MDIC_READ, &control)) {
        pc_log("network: the PHY does not answer (MDIC %08x)", read(MDIC));
    } else {
        was = control;
        control = (uint16_t)((control & ~PHY_POWER_DOWN) | PHY_AUTONEG | PHY_RESTART_AUTONEG);
        bool written = phy(PHY_CONTROL, MDIC_WRITE, &control);
        pc_log("network: PHY control %04x, now %04x%s", was, control,
               written ? "" : " (not written)");
    }
    if (held) phy_release();
}

static bool reset_82574(void) {
    write(IMC, ~0u);
    write(CTRL, read(CTRL) | CTRL_RST);
    delay_us(1000);
    if (!waited(CTRL, CTRL_RST, 0, 1000000)) return failed("its reset did not finish");
    write(IMC, ~0u);
    (void)read(ICR);
    write(CTRL, read(CTRL) | CTRL_SLU | CTRL_ASDE);
    return true;
}

static bool reset(void) {
    /* The firmware's DMA stopped, then the reset (Linux's igc_reset_hw). */
    write(CTRL, read(CTRL) | CTRL_MASTER_DISABLE);
    (void)waited(STATUS, STATUS_MASTER_ENABLE, 0, 800000);
    write(EIMC, ~0u);
    write(i225 ? IMC_I225 : IMC, ~0u);
    write(RCTL, 0);
    write(TCTL, TCTL_PSP);
    (void)read(STATUS);
    delay_us(10000);
    write(CTRL, read(CTRL) | CTRL_RST);
    delay_us(5000);
    if (!waited(CTRL, CTRL_RST, 0, 1000000)) return failed("its reset did not finish");
    /* The NVM's load, which a card without one (QEMU's) never reports done:
     * waited for, not required, as Linux's igc_reset_hw_base. */
    (void)waited(EECD, EECD_AUTO_RD, EECD_AUTO_RD, 100000);
    write(EIMC, ~0u);
    write(i225 ? IMC_I225 : IMC, ~0u);
    write(CTRL_EXT, read(CTRL_EXT) | CTRL_EXT_DRV_LOAD);
    write(CTRL, (read(CTRL) | CTRL_SLU) & ~(uint32_t)(CTRL_FRCSPD | CTRL_FRCDPX));
    phy_up();
    return true;
}

/* The MAC address: the first receive address, or on the 82574L the EEPROM's
 * first three words (EERD: the word's address from bit 2, done at bit 1). */
static bool mac_address(uint8_t mac[6]) {
    uint32_t low = read(RAL), high = read(RAH);
    if (!(high >> 31)) {
        if (!legacy) return false;
        uint32_t words[3];
        for (unsigned i = 0; i < 3; ++i) {
            write(EERD, i << 2 | 1);
            if (!wait_until((words[i] = read(EERD)) & 2, 10000)) return false;
        }
        low = words[0] >> 16 | (words[1] & 0xffff0000);
        high = words[2] >> 16;
    }
    for (unsigned i = 0; i < 4; ++i) mac[i] = (uint8_t)(low >> (8 * i));
    mac[4] = (uint8_t)high;
    mac[5] = (uint8_t)(high >> 8);
    if (!mac_valid(mac)) return false;
    if (legacy) {
        write(RAL, low);
        write(RAH, (high & 0xffff) | 1u << 31);
    }
    return true;
}

/* A queue of 8 descriptors prefetched, each written back at once: nothing
 * else (no interrupt) would flush a partial batch. */
static bool queue_enable(unsigned queue, unsigned host) {
    write(queue + QUEUE_CONTROL, QUEUE_ENABLE | 8 | host << 8 | 1 << 16);
    return waited(queue + QUEUE_CONTROL, QUEUE_ENABLE, QUEUE_ENABLE, 10000);
}

static void queue_ring(unsigned queue, const struct descriptor *ring) {
    write(queue + BASE_LOW, (uint32_t)(uintptr_t)ring);
    write(queue + BASE_HIGH, (uint32_t)((uint64_t)(uintptr_t)ring >> 32));
    write(queue + LENGTH, sizeof(rx));
}

static bool start(struct net_device *device) {
    i225 = i225_family(card);
    legacy = card == cards[1];
    rx_queue = legacy ? RX_QUEUE_82574 : RX_QUEUE;
    tx_queue = legacy ? TX_QUEUE_82574 : TX_QUEUE;
    pc_log("network: %04x:%04x at %02x:%02x.%u, %s", card->vendor, card->id, card->bus,
           card->device, card->function, i225 ? "I225/I226" : legacy ? "82574L" : "82576");
    pci_enable(card);
    registers = card->mapped[0];
    if (!(legacy ? reset_82574() : reset())) return false;
    if (!mac_address(device->mac)) return failed("no MAC address");
    pc_log("network: MAC %02x:%02x:%02x:%02x:%02x:%02x, status %08x", device->mac[0],
           device->mac[1], device->mac[2], device->mac[3], device->mac[4], device->mac[5],
           read(STATUS));
    for (unsigned i = 0; i < 128; ++i) write(MTA + 4 * i, 0);
    for (unsigned i = 0; i < RING; ++i) {
        rx_arm(i);
        tx[i] = (struct descriptor){0};
    }
    rx_next = tx_tail = tx_clean = 0;
    rx_skip = false;
    barrier();
    /* Receive: the ring, its queue enabled, then all but one descriptor
     * given to the hardware, then the receiver on. */
    if (!legacy) {
        write(rx_queue + QUEUE_CONTROL, 0);
        (void)waited(rx_queue + QUEUE_CONTROL, QUEUE_ENABLE, 0, 10000);
    }
    queue_ring(rx_queue, rx);
    if (!legacy) write(rx_queue + SRRCTL, SRRCTL_SETUP);
    write(rx_queue + HEAD, 0);
    if (!legacy) {
        write(rx_queue + TAIL, 0);
        if (!queue_enable(rx_queue, 8)) return failed("its receive queue did not start");
    }
    write(rx_queue + TAIL, RING - 1);
    write(RCTL, RCTL_EN | RCTL_BAM | RCTL_SECRC);
    queue_ring(tx_queue, tx);
    write(tx_queue + HEAD, 0);
    write(tx_queue + TAIL, 0);
    if (legacy) {
        write(TIPG, 0x0060200a);
    } else if (!queue_enable(tx_queue, 1)) {
        write(RCTL, 0);
        write(rx_queue + QUEUE_CONTROL, 0);
        return failed("its transmit queue did not start");
    }
    write(TCTL, TCTL_EN | TCTL_PSP | 15u << 4 | 63u << 12 | TCTL_RTLC);
    return running = true;
}

bool intel_ethernet_init(struct net_device *device) {
    *device = (struct net_device){
        .online = online, .link = link, .poll = poll, .send = send, .stop = stop};
    running = false;
    for (unsigned i = 0; i < 2 && !running; ++i)
        if ((card = cards[i])) (void)start(device);
    return running;
}
