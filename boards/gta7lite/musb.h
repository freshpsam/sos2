#ifndef SOS2_GTA7LITE_MUSB_H
#define SOS2_GTA7LITE_MUSB_H
#include "platform.h"
#include "wire.h"

/* MT6765's Mentor MUSB controller and its PHY's signals, as a device (usb.c)
 * and as a host (usb_host.c): the registers both use (Linux's musb_regs.h),
 * polled, with programmed I/O. MediaTek's controller clears an interrupt
 * flag when it is written back (generic_interrupt). */
enum {
    MUSB = 0x11200000,
    PHY = 0x11cc0800,
    PHY_DTM1 = 0x6c, /* 16 RG_UART_EN; [13:8] forced, [5:0] their values: 5 BVALID,
                      * 4 SESSEND, 3 AVALID, 2 VBUSVALID, 1 IDDIG, 0 IDPULLUP */
    FADDR = 0x00,
    POWER = 0x01,
    INTRTX = 0x02,
    INTRRX = 0x04,
    INTRTXE = 0x06,
    INTRRXE = 0x08,
    INTRUSB = 0x0a,
    INTRUSBE = 0x0b,
    INDEX = 0x0e,
    TXMAXP = 0x10, /* 0x10-0x1f: the endpoint INDEX selects */
    CSR0 = 0x12,
    TXCSR = 0x12,
    RXMAXP = 0x14,
    RXCSR = 0x16,
    COUNT0 = 0x18,
    RXCOUNT = 0x18,
    TYPE0 = 0x1a,
    NAKLIMIT0 = 0x1b,
    RXTYPE = 0x1c,
    RXINTERVAL = 0x1d,
    FIFO = 0x20, /* then 4 bytes per endpoint */
    DEVCTL = 0x60,
    TXFIFOSZ = 0x62,
    RXFIFOSZ = 0x63,
    TXFIFOADD = 0x64,
    RXFIFOADD = 0x66,
    SWRST = 0x74,
    EPINFO = 0x78,
    /* An endpoint's target in multipoint mode, 8 bytes from 0x80 apart:
     * TXFUNCADDR, -, TXHUBADDR, TXHUBPORT, RXFUNCADDR, -, RXHUBADDR, RXHUBPORT. */
    TXFUNCADDR = 0x80,
    RXFUNCADDR = 0x84,
    L1INTM = 0xa4,
    POWER_RESET = 1u << 3,
    POWER_HSMODE = 1u << 4,
    POWER_HSENAB = 1u << 5,
    POWER_SOFTCONN = 1u << 6,
    RX_PKTRDY = 1u << 0,
    RX_FLUSHFIFO = 1u << 4,
    RX_CLRDATATOG = 1u << 7,
    SWRST_DISUSBRESET = 1u << 0,
    SWRST_SWRST = 1u << 1,
};

static inline uint8_t read8(unsigned offset) { return mmio_read8(MUSB + offset); }

static inline uint16_t read16(unsigned offset) { return mmio_read16(MUSB + offset); }

static inline void write8(unsigned offset, uint8_t value) { mmio_write8(MUSB + offset, value); }

static inline void write16(unsigned offset, uint16_t value) { mmio_write16(MUSB + offset, value); }

static inline void phy(unsigned offset, uint32_t clear, uint32_t set) {
    mmio_write32(PHY + offset, (mmio_read32(PHY + offset) & ~clear) | set);
}

/* The FIFO takes and gives four bytes per 32-bit access, in order. */
static inline void fifo_write(unsigned endpoint, const uint8_t *data, unsigned n) {
    uintptr_t fifo = MUSB + FIFO + 4 * endpoint;
    unsigned i = 0;
    for (; i + 4 <= n; i += 4) mmio_write32(fifo, le32(data + i));
    for (; i < n; ++i) mmio_write8(fifo, data[i]);
}

static inline void fifo_read(unsigned endpoint, uint8_t *out, unsigned n) {
    uintptr_t fifo = MUSB + FIFO + 4 * endpoint;
    unsigned i = 0;
    for (; i + 4 <= n; i += 4) put32(out + i, mmio_read32(fifo));
    for (; i < n; ++i) out[i] = mmio_read8(fifo);
}

/* After a reset: no interrupt enabled or pending, and none let through to the
 * interrupt controller (L1INTM), as both drivers poll. */
static inline void quiet(void) {
    mmio_write32(MUSB + L1INTM, 0);
    write16(INTRTXE, 0);
    write16(INTRRXE, 0);
    write8(INTRUSBE, 0);
    write16(INTRTX, 0xffff);
    write16(INTRRX, 0xffff);
    write8(INTRUSB, 0xff);
}
#endif
