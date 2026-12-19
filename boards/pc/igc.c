#include "pc.h"
#include "net_device.h"
#include "platform.h"

/* Intel's 2.5 Gb/s Ethernet controllers (I225 and I226, Linux's igc), the
 * network stack's device (include/net_device.h) on many PCs since 2020, and
 * the 82576 (igb), whose registers they keep and which QEMU emulates: one
 * receive and one transmit queue of advanced descriptors, 2 KiB buffers in
 * BSS, polled with interrupts masked. The port reset (CTRL.RST) has the
 * NVM load the MAC address into the first receive address; the internal
 * PHY, reached under the semaphore the NIC's firmware shares on the I225,
 * is powered up and autonegotiates,
 * since an operating system shutting down (Linux's igc) may have powered it
 * down. Transmissions are cleaned by the head the hardware reports.
 * https://www.intel.com/content/www/us/en/content-details/621524 (I225/I226
 * datasheet: 8, the registers; 7.1 and 7.2, receive and transmit; Linux's
 * drivers/net/ethernet/intel/igc for the order of the start)
 * https://www.intel.com/content/www/us/en/content-details/333865 (82576) */
enum {
    CTRL = 0x0000,
    STATUS = 0x0008,
    EECD = 0x0010,
    CTRL_EXT = 0x0018,
    MDIC = 0x0020,
    IMC_82576 = 0x00d8,
    RCTL = 0x0100,
    TCTL = 0x0400,
    IMC_I225 = 0x150c,
    EIMC = 0x1528,
    SWSM = 0x5b50,
    SW_FW_SYNC = 0x5b5c,
    MTA = 0x5200,
    RAL = 0x5400,
    RAH = 0x5404,
    RDBAL = 0xc000,
    RDBAH = 0xc004,
    RDLEN = 0xc008,
    SRRCTL = 0xc00c,
    RDH = 0xc010,
    RDT = 0xc018,
    RXDCTL = 0xc028,
    TDBAL = 0xe000,
    TDBAH = 0xe004,
    TDLEN = 0xe008,
    TDH = 0xe010,
    TDT = 0xe018,
    TXDCTL = 0xe028,
    CTRL_MASTER_DISABLE = 1 << 2,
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
    RX_DD = 1 << 0,
    RX_EOP = 1 << 1,
    RX_ERROR = 1u << 31, /* RXE: a CRC, symbol or size error */
    /* An advanced data descriptor: its type, end of packet, the CRC
     * inserted, status reported, extended. */
    TX_COMMAND = 3 << 20 | 1 << 24 | 1 << 25 | 1 << 27 | 1 << 29,
};

#define RING   64
#define BUFFER 2048

struct rx_descriptor {
    uint64_t buffer, header; /* read; written back as below */
};

struct rx_written {
    uint32_t info, hash, status;
    uint16_t length, vlan;
};

struct tx_descriptor {
    uint64_t buffer;
    uint32_t command, offload; /* offload: the payload length from bit 14 */
};

_Static_assert(sizeof(struct rx_descriptor) == 16 && sizeof(struct rx_written) == 16 &&
                   sizeof(struct tx_descriptor) == 16,
               "advanced descriptors are 16 bytes");

static struct rx_descriptor rx[RING] __attribute__((aligned(128)));
static struct tx_descriptor tx[RING] __attribute__((aligned(128)));
static uint8_t rx_buffers[RING][BUFFER] __attribute__((aligned(BUFFER)));
static uint8_t tx_buffers[RING][BUFFER] __attribute__((aligned(BUFFER)));
static const struct pci_function *card;
static struct net_device *net;
static uintptr_t registers;
static unsigned rx_next, tx_tail, tx_clean;
static bool running, i225;

static uint32_t read(unsigned offset) { return mmio_read32(registers + offset); }

static void write(unsigned offset, uint32_t value) { mmio_write32(registers + offset, value); }

static const uint16_t i225_ids[] = {0x15f2, 0x15f3, 0x15f7, 0x15f8, 0x15fd, 0x0d9f, 0x3100, 0x3101,
                                    0x3102, 0x5502, 0x5503, 0x125b, 0x125c, 0x125d, 0x125e, 0x125f};

static bool i225_family(const struct pci_function *f) {
    for (unsigned i = 0; i < sizeof(i225_ids) / sizeof(i225_ids[0]); ++i)
        if (f->id == i225_ids[i]) return true;
    return false;
}

void igc_probe(struct platform_devices *d) {
    card = 0;
    for (unsigned i = 0; !card; ++i) {
        struct pci_function *f = pci_find(0x020000, 0xffff00, i);
        if (!f) return;
        if (f->vendor == 0x8086 && (i225_family(f) || f->id == 0x10c9) &&
            f->bar_size[0] >= 0xe02c && pci_map(d, f, 0))
            card = f;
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

static void rx_arm(unsigned i) {
    rx[i] = (struct rx_descriptor){(uintptr_t)rx_buffers[i], 0};
}

static bool rx_skip;

static void poll(void (*receive)(const void *, unsigned)) {
    if (!running) return;
    for (unsigned budget = 0; budget < 32; ++budget) {
        volatile const struct rx_written *d = (volatile const void *)&rx[rx_next];
        uint32_t status = d->status;
        if (!(status & RX_DD)) break;
        barrier();
        unsigned length = d->length;
        if (!(status & RX_EOP)) {
            rx_skip = true;
        } else if (rx_skip) {
            rx_skip = false;
        } else if (!(status & RX_ERROR) && length >= 14 && length <= NET_FRAME_MAX) {
            receive(rx_buffers[rx_next], length);
            ++net->rx_packets;
        }
        rx_arm(rx_next);
        barrier();
        write(RDT, rx_next);
        rx_next = (rx_next + 1) % RING;
    }
}

static bool send(const void *frame, unsigned length) {
    if (!running || !length || length > NET_FRAME_MAX) return false;
    /* Reclaim descriptors only once hardware writes back DD (bit 0 of word 3);
     * TDH advances on descriptor prefetch before PCIe DMA reads tx_buffers. */
    while (tx_clean != tx_tail &&
           (((const volatile struct tx_descriptor *)&tx[tx_clean])->offload & 1))
        tx_clean = (tx_clean + 1) % RING;
    barrier();
    unsigned next = (tx_tail + 1) % RING;
    if (next == tx_clean) return false;
    memcpy(tx_buffers[tx_tail], frame, length);
    tx[tx_tail] = (struct tx_descriptor){(uintptr_t)tx_buffers[tx_tail], TX_COMMAND | length,
                                         (uint32_t)length << 14};
    barrier();
    tx_tail = next;
    write(TDT, tx_tail);
    ++net->tx_packets;
    return true;
}

static void stop(void) {
    if (!running) return;
    write(RCTL, 0);
    write(TCTL, TCTL_PSP);
    running = false;
}

static bool waited(unsigned offset, uint32_t mask, uint32_t value, uint32_t timeout_us) {
    for (uint64_t deadline = time_us() + timeout_us; (read(offset) & mask) != value;)
        if (time_us() > deadline) return false;
    return true;
}

/* A PHY register through MDIC. */
static bool phy(unsigned reg, uint32_t operation, uint16_t *value) {
    write(MDIC, (operation == MDIC_WRITE ? *value : 0) | reg << 16 | MDIC_PHY | operation);
    uint32_t mdic = 0;
    for (uint64_t deadline = time_us() + 100000; !((mdic = read(MDIC)) & MDIC_READY);)
        if (time_us() > deadline) return false;
    if (mdic & MDIC_ERROR) return false;
    if (operation == MDIC_READ) *value = (uint16_t)mdic;
    return true;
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
        write(SWSM, read(SWSM) & ~(uint32_t)(SWSM_SMBI | SWSM_SWESMBI));
    }
    return false;
}

static void semaphore_release(void) { write(SWSM, read(SWSM) & ~(uint32_t)(SWSM_SMBI | SWSM_SWESMBI)); }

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
    if (i225 && !held) pc_log("network: the PHY semaphore stayed taken (SW_FW_SYNC %08x)", read(SW_FW_SYNC));
    uint16_t control, was;
    if (!phy(PHY_CONTROL, MDIC_READ, &control)) {
        pc_log("network: the PHY does not answer (MDIC %08x)", read(MDIC));
    } else {
        was = control;
        control = (uint16_t)((control & ~PHY_POWER_DOWN) | PHY_AUTONEG | PHY_RESTART_AUTONEG);
        bool written = phy(PHY_CONTROL, MDIC_WRITE, &control);
        pc_log("network: PHY control %04x, now %04x%s", was, control, written ? "" : " (not written)");
    }
    if (held) phy_release();
}

static bool mac_address(uint8_t mac[6]) {
    uint32_t low = read(RAL), high = read(RAH);
    if (!(high >> 31)) return false;
    for (unsigned i = 0; i < 4; ++i) mac[i] = (uint8_t)(low >> (8 * i));
    mac[4] = (uint8_t)high;
    mac[5] = (uint8_t)(high >> 8);
    bool zero = true;
    for (unsigned i = 0; i < 6; ++i) zero &= !mac[i];
    return !zero && !(mac[0] & 1);
}

bool igc_init(const struct platform_devices *devices, struct net_device *device) {
    (void)devices;
    net = device;
    *device = (struct net_device){
        .online = online, .link = link, .poll = poll, .send = send, .stop = stop};
    running = false;
    if (!card) return false;
    i225 = i225_family(card);
    pc_log("network: %04x:%04x at %02x:%02x.%u, %s", card->vendor, card->id, card->bus, card->device,
           card->function, i225 ? "I225/I226" : "82576");
    pci_enable(card);
    registers = card->mapped[0];
    /* The firmware's DMA stopped, then the reset (Linux's igc_reset_hw). */
    write(CTRL, read(CTRL) | CTRL_MASTER_DISABLE);
    (void)waited(STATUS, STATUS_MASTER_ENABLE, 0, 800000);
    write(EIMC, ~0u);
    write(i225 ? IMC_I225 : IMC_82576, ~0u);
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
    write(i225 ? IMC_I225 : IMC_82576, ~0u);
    write(CTRL_EXT, read(CTRL_EXT) | CTRL_EXT_DRV_LOAD);
    write(CTRL, (read(CTRL) | CTRL_SLU) & ~(uint32_t)(CTRL_FRCSPD | CTRL_FRCDPX));
    phy_up();
    if (!mac_address(device->mac)) return failed("no MAC address");
    pc_log("network: MAC %02x:%02x:%02x:%02x:%02x:%02x, status %08x", device->mac[0], device->mac[1],
           device->mac[2], device->mac[3], device->mac[4], device->mac[5], read(STATUS));
    for (unsigned i = 0; i < 128; ++i) write(MTA + 4 * i, 0);
    for (unsigned i = 0; i < RING; ++i) {
        rx_arm(i);
        tx[i] = (struct tx_descriptor){0};
    }
    rx_next = tx_tail = tx_clean = 0;
    rx_skip = false;
    barrier();
    /* Receive: the ring, its queue enabled, then all but one descriptor
     * given to the hardware, then the receiver on. */
    write(RXDCTL, 0);
    (void)waited(RXDCTL, QUEUE_ENABLE, 0, 10000);
    write(RDBAL, (uint32_t)(uintptr_t)rx);
    write(RDBAH, (uint32_t)((uint64_t)(uintptr_t)rx >> 32));
    write(RDLEN, sizeof(rx));
    write(SRRCTL, SRRCTL_SETUP);
    write(RDH, 0);
    write(RDT, 0);
    /* Prefetch at 8 free, write back each descriptor: nothing else (no
     * interrupt) would flush a partial batch. */
    write(RXDCTL, QUEUE_ENABLE | 8 | 8 << 8 | 1 << 16);
    if (!waited(RXDCTL, QUEUE_ENABLE, QUEUE_ENABLE, 10000)) return failed("its receive queue did not start");
    write(RDT, RING - 1);
    write(RCTL, RCTL_EN | RCTL_BAM | RCTL_SECRC);
    write(TDBAL, (uint32_t)(uintptr_t)tx);
    write(TDBAH, (uint32_t)((uint64_t)(uintptr_t)tx >> 32));
    write(TDLEN, sizeof(tx));
    write(TDH, 0);
    write(TDT, 0);
    write(TXDCTL, QUEUE_ENABLE | 8 | 1 << 8 | 1 << 16);
    if (!waited(TXDCTL, QUEUE_ENABLE, QUEUE_ENABLE, 10000)) {
        write(RCTL, 0);
        write(RXDCTL, 0);
        return failed("its transmit queue did not start");
    }
    write(TCTL, TCTL_EN | TCTL_PSP | 15u << 4 | 63u << 12 | TCTL_RTLC);
    running = true;
    return true;
}
