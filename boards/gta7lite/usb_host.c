#include "gta7lite.h"
#include "usb_host.h"
#include "platform.h"

/* The USB port as a host, for a keyboard or mouse that typec.c found and
 * powers: MT6765's MUSB controller (usb.c's, which lets it go meanwhile) in
 * host mode, polled, programmed I/O. Started as MediaTek's do_host_work
 * starts it (drivers/misc/mediatek/usb20/mt6765/usb20_host.c in
 * https://github.com/gta7lite/android_kernel_samsung_mt6765): the session
 * ended, the PHY's forced signals set idle (SESSEND, no VBUS valid) for
 * 5 ms, the session begun, then the PHY's host mode (IDDIG 0 as an
 * A-device, VBUS valid), here after a soft reset of the controller. Then as
 * Linux's musb_host.c drives one: a device's connection (INTRUSB CONN),
 * 100 ms to settle, the bus reset (POWER RESET, 50 ms, as musb_port_reset
 * holds it), its speed (POWER HSMODE, else DEVCTL LSDEV or full), and
 * control transfers on endpoint 0 (CSR0's SETUPPKT, REQPKT and STATUSPKT
 * stages) to the address in its multipoint function address register.
 * Each HID interrupt IN endpoint gets an Rx endpoint of its own (1, 2, ...)
 * with a 64-byte FIFO: its type, interval and the device's address set, the
 * controller polls the device at that interval while REQPKT is set and
 * keeps the data toggle. MediaTek's controller clears an interrupt flag
 * when it is written back (usb.c). Register layout: Linux's musb_regs.h. */
enum {
    MUSB = 0x11200000,
    PHY = 0x11cc0800,
    /* [13:8] forced, [5:0] values: 5 BVALID, 4 SESSEND, 3 AVALID, 2 VBUSVALID,
     * 1 IDDIG, 0 IDPULLUP */
    PHY_DTM1 = 0x6c,
    FADDR = 0x00,
    POWER = 0x01,
    INTRTX = 0x02,
    INTRRX = 0x04,
    INTRTXE = 0x06,
    INTRRXE = 0x08,
    INTRUSB = 0x0a,
    INTRUSBE = 0x0b,
    INDEX = 0x0e,
    CSR0 = 0x12,
    RXMAXP = 0x14,
    RXCSR = 0x16,
    COUNT0 = 0x18,
    RXCOUNT = 0x18,
    TYPE0 = 0x1a,
    NAKLIMIT0 = 0x1b,
    RXTYPE = 0x1c,
    RXINTERVAL = 0x1d,
    FIFO = 0x20,
    DEVCTL = 0x60,
    RXFIFOSZ = 0x63,
    RXFIFOADD = 0x66,
    SWRST = 0x74,
    L1INTM = 0xa4,
    /* An endpoint's target in multipoint mode, 8 bytes from 0x80 apart:
     * TXFUNCADDR, -, TXHUBADDR, TXHUBPORT, RXFUNCADDR, -, RXHUBADDR, RXHUBPORT. */
    TXFUNCADDR = 0x80,
    RXFUNCADDR = 0x84,
    POWER_RESET = 1u << 3,
    POWER_HSMODE = 1u << 4,
    POWER_HSENAB = 1u << 5,
    INTR_BABBLE = 1u << 2,
    INTR_CONNECT = 1u << 4,
    INTR_DISCONNECT = 1u << 5,
    INTR_VBUS_ERROR = 1u << 7,
    DEVCTL_SESSION = 1u << 0,
    DEVCTL_HOST = 1u << 2,
    DEVCTL_LOW_SPEED = 1u << 5,
    CSR0_RXPKTRDY = 1u << 0,
    CSR0_TXPKTRDY = 1u << 1,
    CSR0_RXSTALL = 1u << 2,
    CSR0_SETUPPKT = 1u << 3,
    CSR0_ERROR = 1u << 4,
    CSR0_REQPKT = 1u << 5,
    CSR0_STATUSPKT = 1u << 6,
    CSR0_NAKTIMEOUT = 1u << 7,
    CSR0_FLUSHFIFO = 1u << 8,
    CSR0_DIS_PING = 1u << 11, /* no PING tokens in the status stage, as Linux sends it */
    CSR0_FAILED = CSR0_RXSTALL | CSR0_ERROR | CSR0_NAKTIMEOUT,
    RX_PKTRDY = 1u << 0,
    RX_ERROR = 1u << 2,
    RX_NAKTIMEOUT = 1u << 3,
    RX_FLUSHFIFO = 1u << 4,
    RX_REQPKT = 1u << 5,
    RX_STALL = 1u << 6,
    RX_CLRDATATOG = 1u << 7,
    RX_FAILED = RX_ERROR | RX_NAKTIMEOUT | RX_STALL,
    SWRST_DISUSBRESET = 1u << 0,
    SWRST_SWRST = 1u << 1,
    PACKET0 = 64,
    FIFO_64 = 3, /* 2^(3+3) bytes */
    ENDPOINTS = 3, /* Rx endpoints 1 to 3 for interrupt IN */
    REPORT = 64,
    SETTLE_US = 100000,
    BUS_RESET_US = 50000,
    RECOVERY_US = 10000,
    ERRORS = 8,
    ADDRESS = 1,
};

struct endpoint {
    bool used, armed;
    uint8_t dci;
    uint32_t length;
    unsigned errors;
};

static struct {
    bool running, connected, attached, failed;
    uint64_t settle_at;
    enum usb_speed speed;
    uint8_t address;
    uint16_t packet;
    struct endpoint in[ENDPOINTS + 1]; /* by Rx endpoint, from 1 */
    const char *problem;
    uint8_t report[REPORT] __attribute__((aligned(4)));
} host;

static uint8_t read8(unsigned offset) { return mmio_read8(MUSB + offset); }

static uint16_t read16(unsigned offset) { return mmio_read16(MUSB + offset); }

static void write8(unsigned offset, uint8_t value) { mmio_write8(MUSB + offset, value); }

static void write16(unsigned offset, uint16_t value) { mmio_write16(MUSB + offset, value); }

/* The PHY's forced UTMI signals: all six forced, these values. */
static void phy_signals(uint32_t values) {
    uint32_t v = mmio_read32(PHY + PHY_DTM1);
    mmio_write32(PHY + PHY_DTM1, (v & ~0x3fu) | 0x3fu << 8 | values);
}

static void fifo_write(unsigned endpoint, const uint8_t *data, unsigned n) {
    uintptr_t fifo = MUSB + FIFO + 4 * endpoint;
    unsigned i = 0;
    for (; i + 4 <= n; i += 4)
        mmio_write32(fifo, (uint32_t)data[i] | (uint32_t)data[i + 1] << 8 |
                               (uint32_t)data[i + 2] << 16 | (uint32_t)data[i + 3] << 24);
    for (; i < n; ++i) mmio_write8(fifo, data[i]);
}

static void fifo_read(unsigned endpoint, uint8_t *out, unsigned n) {
    uintptr_t fifo = MUSB + FIFO + 4 * endpoint;
    unsigned i = 0;
    for (; i + 4 <= n; i += 4) {
        uint32_t word = mmio_read32(fifo);
        out[i] = (uint8_t)word;
        out[i + 1] = (uint8_t)(word >> 8);
        out[i + 2] = (uint8_t)(word >> 16);
        out[i + 3] = (uint8_t)(word >> 24);
    }
    for (; i < n; ++i) out[i] = mmio_read8(fifo);
}

/* TYPE0/TXTYPE/RXTYPE's speed bits for the device (Linux: musb_urb_enqueue). */
static uint8_t speed_bits(void) {
    return host.speed == USB_LOW_SPEED ? 0xc0 : host.speed == USB_FULL_SPEED ? 0x80 : 0x40;
}

/* Endpoint 0's CSR once it has none of `bits` (true), or a failure bit or
 * the transfer's deadline passed (false, the failure cleared and the FIFO
 * flushed). */
static bool ep0_wait(uint16_t bits, bool set, uint64_t deadline) {
    for (;;) {
        write8(INDEX, 0);
        uint16_t csr = read16(CSR0);
        if (csr & CSR0_FAILED) {
            write16(CSR0, 0);
            write16(CSR0, CSR0_FLUSHFIFO);
            write16(CSR0, 0);
            return false;
        }
        if (set ? (csr & bits) : !(csr & bits)) return true;
        if (!host.connected || time_us() >= deadline) {
            write16(CSR0, 0);
            return false;
        }
    }
}

static bool control(unsigned slot, uint8_t type, uint8_t request, uint16_t value, uint16_t index,
                    void *data, uint16_t length, uint32_t timeout_us) {
    if (slot != 1 || !host.connected || (length && !data)) return false;
    uint8_t setup[8] = {type, request, (uint8_t)value, (uint8_t)(value >> 8), (uint8_t)index,
                        (uint8_t)(index >> 8), (uint8_t)length, (uint8_t)(length >> 8)};
    bool in = type & 0x80;
    /* One deadline for the whole transfer, as EHCI's and xHCI's: NAKs are
     * retried without limit (NAKLIMIT0 0), and a device answering each
     * packet just in time must not hold the main loop, and its watchdog,
     * for a wait per packet. */
    uint64_t deadline = time_us() + timeout_us;
    /* A device may answer short: what it leaves out reads as zeros, not as
     * an earlier device's bytes. */
    if (in && length) memset(data, 0, length);
    write8(INDEX, 0);
    write8(TXFUNCADDR, host.address);
    write8(TXFUNCADDR + 2, 0); /* no hub: TXHUBADDR, TXHUBPORT */
    write8(TXFUNCADDR + 3, 0);
    write8(RXFUNCADDR, host.address);
    write8(RXFUNCADDR + 2, 0);
    write8(RXFUNCADDR + 3, 0);
    write8(TYPE0, speed_bits());
    write8(NAKLIMIT0, 0);
    fifo_write(0, setup, 8);
    write16(CSR0, CSR0_SETUPPKT | CSR0_TXPKTRDY);
    if (!ep0_wait(CSR0_TXPKTRDY, false, deadline)) return false;
    uint8_t *p = data;
    for (unsigned done = 0; done < length;) {
        unsigned n = length - done < host.packet ? length - done : host.packet;
        if (in) {
            write16(CSR0, CSR0_REQPKT);
            if (!ep0_wait(CSR0_RXPKTRDY, true, deadline)) return false;
            unsigned got = read8(COUNT0) & 0x7f;
            unsigned take = got > length - done ? length - done : got;
            fifo_read(0, p + done, take);
            write16(CSR0, got > take ? (1u << 8) : 0); /* FlushFIFO if overlong, else RxPktRdy cleared */
            done += take;
            if (got < host.packet) break; /* a short packet ends the stage */
        } else {
            fifo_write(0, p + done, n);
            write16(CSR0, CSR0_TXPKTRDY);
            if (!ep0_wait(CSR0_TXPKTRDY, false, deadline)) return false;
            done += n;
        }
    }
    /* The status stage, the other way. */
    if (in && length) {
        write16(CSR0, CSR0_STATUSPKT | CSR0_TXPKTRDY | CSR0_DIS_PING);
        if (!ep0_wait(CSR0_TXPKTRDY, false, deadline)) return false;
    } else {
        write16(CSR0, CSR0_STATUSPKT | CSR0_REQPKT | CSR0_DIS_PING);
        if (!ep0_wait(CSR0_RXPKTRDY, true, deadline)) return false;
    }
    write16(CSR0, 0);
    return true;
}

static void addressed(unsigned slot, uint8_t address, uint16_t packet) {
    if (slot != 1) return;
    host.address = address;
    host.packet = packet && packet <= PACKET0 ? packet : 8;
}

static bool open_in(unsigned slot, uint8_t dci, uint16_t max_packet, uint8_t interval) {
    if (slot != 1 || !(dci & 1) || !max_packet || max_packet > REPORT) return false;
    for (unsigned ep = 1; ep <= ENDPOINTS; ++ep) {
        struct endpoint *e = &host.in[ep];
        if (e->used) continue;
        *e = (struct endpoint){.used = true, .dci = dci, .length = max_packet};
        write8(INDEX, (uint8_t)ep);
        write8(RXFIFOSZ, FIFO_64);
        write16(RXFIFOADD, (uint16_t)(PACKET0 * ep / 8));
        write16(RXMAXP, max_packet);
        write8(RXTYPE, speed_bits() | 3u << 4 | (dci / 2u));
        write8(RXINTERVAL, interval ? interval : 1);
        write8(RXFUNCADDR + 8 * ep, host.address);
        write8(RXFUNCADDR + 8 * ep + 2, 0);
        write8(RXFUNCADDR + 8 * ep + 3, 0);
        write16(RXCSR, RX_FLUSHFIFO | RX_CLRDATATOG);
        write16(RXCSR, RX_FLUSHFIFO | RX_CLRDATATOG);
        write8(INDEX, 0);
        return true;
    }
    return false;
}

static bool interrupt_in(const struct usb_endpoint *e, void *data, uint32_t length) {
    (void)data; /* reports are read from the FIFO, then go to usb_hid_report */
    for (unsigned ep = 1; e->slot == 1 && ep <= ENDPOINTS; ++ep)
        if (host.in[ep].used && host.in[ep].dci == e->dci) {
            if (length < host.in[ep].length) host.in[ep].length = length;
            write8(INDEX, (uint8_t)ep);
            write16(RXCSR, RX_REQPKT);
            write8(INDEX, 0);
            host.in[ep].armed = true;
            return true;
        }
    return false;
}

/* A receive endpoint let go: its FIFO flushed and its request cleared.
 * Leaves INDEX on it. */
static void free_endpoint(unsigned ep) {
    if (host.in[ep].used) {
        write8(INDEX, (uint8_t)ep);
        write16(RXCSR, RX_FLUSHFIFO);
        write16(RXCSR, 0);
    }
    host.in[ep] = (struct endpoint){0};
}

/* An endpoint whose interface did not attach let go, for a later one. */
static void close_in(unsigned slot, uint8_t dci) {
    for (unsigned ep = 1; slot == 1 && ep <= ENDPOINTS; ++ep)
        if (host.in[ep].used && host.in[ep].dci == dci) free_endpoint(ep);
    write8(INDEX, 0);
}

static const struct usb_host musb_host = {control, interrupt_in, addressed, open_in, close_in};

static void forget_device(void) {
    if (host.attached || host.failed) usb_hid_detach(&musb_host, 1);
    for (unsigned ep = 1; ep <= ENDPOINTS; ++ep) free_endpoint(ep);
    write8(INDEX, 0);
    host.attached = host.failed = host.connected = false;
    host.settle_at = 0;
}

const char *gta7lite_usb_host_start(void) {
    if (host.running) return 0;
    const char *error = gta7lite_usb_release();
    if (error) return error;
    memset(&host, 0, sizeof(host));
    /* MediaTek's host start, after a soft reset: the session ended, the PHY
     * idle (IDPULLUP, SESSEND) 5 ms, the session begun, then host mode
     * (IDPULLUP, VBUSVALID, AVALID, BVALID; IDDIG 0: an A-device). */
    write16(SWRST, read16(SWRST) | SWRST_DISUSBRESET | SWRST_SWRST);
    barrier();
    delay_us(100);
    mmio_write32(MUSB + L1INTM, 0);
    write16(INTRTXE, 0);
    write16(INTRRXE, 0);
    write8(INTRUSBE, 0);
    write16(INTRTX, 0xffff);
    write16(INTRRX, 0xffff);
    write8(INTRUSB, 0xff);
    write8(DEVCTL, 0);
    phy_signals(0x11);
    barrier();
    delay_us(5000);
    write8(DEVCTL, DEVCTL_SESSION);
    phy_signals(0x2d);
    barrier();
    write8(INTRUSBE, INTR_CONNECT | INTR_DISCONNECT | INTR_VBUS_ERROR | INTR_BABBLE);
    write16(INTRTXE, 1);
    write16(INTRRXE, (1u << (ENDPOINTS + 1)) - 2);
    write8(POWER, POWER_HSENAB);
    host.running = true;
    return 0;
}

void gta7lite_usb_host_stop(void) {
    if (!host.running) return;
    forget_device();
    write8(DEVCTL, 0);
    phy_signals(0x11);
    write8(POWER, 0);
    host.running = false;
    host.problem = 0;
    gta7lite_usb_reclaim();
}

/* The device just connected: reset, its speed, enumeration. */
static const char *attach(void) {
    write8(POWER, (uint8_t)(read8(POWER) | POWER_RESET));
    delay_us(BUS_RESET_US);
    write8(POWER, (uint8_t)(read8(POWER) & ~POWER_RESET));
    delay_us(RECOVERY_US);
    uint8_t devctl = read8(DEVCTL);
    if (!(devctl & DEVCTL_HOST)) return "the controller did not stay a host";
    host.speed = read8(POWER) & POWER_HSMODE      ? USB_HIGH_SPEED
                 : devctl & DEVCTL_LOW_SPEED ? USB_LOW_SPEED
                                             : USB_FULL_SPEED;
    host.connected = true;
    host.address = 0;
    host.packet = 8;
    return usb_enumerate(&musb_host, 1, ADDRESS, host.speed);
}

static void endpoint_poll(unsigned ep) {
    struct endpoint *e = &host.in[ep];
    if (!e->used || !e->armed) return;
    write8(INDEX, (uint8_t)ep);
    uint16_t csr = read16(RXCSR);
    if (csr & RX_FAILED) {
        write16(RXCSR, RX_FLUSHFIFO);
        write16(RXCSR, 0);
        if (++e->errors >= ERRORS) {
            e->armed = false;
            usb_hid_detach_endpoint(&musb_host, 1, e->dci);
            host.problem = "it stopped answering";
        } else write16(RXCSR, RX_REQPKT);
    } else if (csr & RX_PKTRDY) {
        unsigned n = read16(RXCOUNT) & 0x1fff;
        if (n > REPORT) n = REPORT;
        fifo_read(ep, host.report, n);
        write16(RXCSR, RX_REQPKT); /* RxPktRdy cleared, the next poll asked for */
        e->errors = 0;
        write8(INDEX, 0);
        usb_hid_report(&musb_host, 1, e->dci, host.report, n);
        return;
    }
    write8(INDEX, 0);
}

void gta7lite_usb_host_poll(void) {
    if (!host.running) return;
    uint8_t flags = read8(INTRUSB);
    if (flags) write8(INTRUSB, flags);
    uint16_t rx = read16(INTRRX), tx = read16(INTRTX);
    if (rx) write16(INTRRX, rx);
    if (tx) write16(INTRTX, tx);
    if (flags & (INTR_DISCONNECT | INTR_BABBLE)) {
        forget_device();
        host.problem = flags & INTR_BABBLE ? "it babbled on the bus" : 0;
    }
    if (flags & INTR_VBUS_ERROR) {
        /* VBUS fell below the session's: the session begun again. */
        forget_device();
        host.problem = "its 5 V supply dropped";
        write8(DEVCTL, DEVCTL_SESSION);
    }
    if (flags & INTR_CONNECT) host.settle_at = time_us() + SETTLE_US;
    if (host.settle_at && time_us() >= host.settle_at && !host.attached && !host.failed) {
        host.settle_at = 0;
        const char *failed = attach();
        host.problem = failed;
        if (failed) {
            host.failed = true;
            usb_hid_detach(&musb_host, 1);
        } else host.attached = true;
    }
    if (!host.attached) return;
    for (unsigned ep = 1; ep <= ENDPOINTS; ++ep) endpoint_poll(ep);
}

const char *gta7lite_usb_host_problem(void) { return host.problem; }
