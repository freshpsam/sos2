#include "qup_i2c.h"

/* Original polled implementation of the QUP v2 register/tag protocol.
 * Hardware register definitions and sequencing were checked against:
 * https://github.com/torvalds/linux/blob/master/drivers/i2c/busses/i2c-qup.c
 * https://github.com/u-boot/u-boot/blob/master/drivers/i2c/qup_i2c.c
 * Each board's buses, pins and clocks: the Redmi 2's in Linux's
 * arch/arm64/boot/dts/qcom/msm8916.dtsi (blsp_i2c2/4/5) and gcc-msm8916.c
 * (XO /1), the Nexus 5's in qcom-msm8974.dtsi (blsp1_i2c2) and
 * gcc-msm8974.c (XO /1): a 19.2 MHz core clock.
 *
 * The register-pointer write keeps the bus active; the read emits the final
 * NACK/STOP. Input block mode handles a 63-byte report plus its two QUP tags
 * even when that exceeds the hardware FIFO. No controller report is split.
 * A register write sends the pointer and one value, then STOP.
 */
#include "io.h"

enum {
    CONFIG = 0x000,
    STATE = 0x004,
    IO_MODE = 0x008,
    SW_RESET = 0x00c,
    OPERATIONAL = 0x018,
    ERROR_FLAGS = 0x01c,
    ERROR_ENABLE = 0x020,
    HW_VERSION = 0x030,
    MX_OUTPUT = 0x100,
    OUT_FIFO = 0x110,
    MX_WRITE = 0x150,
    MX_INPUT = 0x200,
    MX_READ = 0x208,
    IN_FIFO = 0x218,
    CLK_CTL = 0x400,
    I2C_STATUS = 0x404,
    MASTER_GEN = 0x408,
    RESET = 0,
    RUN = 1,
    PAUSE = 3,
    VALID = 1 << 2,
    I2C_MASTER = 1 << 4,
    OUT_SERVICE = 1 << 8,
    IN_SERVICE = 1 << 9,
    IN_BLOCK_REQUEST = 1 << 13,
    INPUT_BLOCK = 1 << 12,
    REPACK = (1 << 14) | (1 << 15),
    CORE_CONFIG = (2 << 8) | 7,
    NO_INPUT = 1 << 7,
    BUS_ACTIVE = 1 << 8,
    BUS_ERRORS = 0x038000fc,
    CORE_ERRORS = 0x7c,
    TAG_START = 0x81,
    TAG_WRITE = 0x82,
    TAG_WRITE_STOP = 0x83,
    TAG_READ_STOP = 0x87,
    TIMEOUT_US = 25000,
    POLL_LIMIT = 100000,
};

#define RECONFIGURE (UINT32_C(1) << 31)

struct deadline {
    uint64_t start;
    unsigned polls;
};

static bool within_deadline(struct deadline *d) {
    return d->polls++ < POLL_LIMIT && time_us() - d->start < TIMEOUT_US;
}

static bool state_is(struct qup_i2c *bus, unsigned mask, unsigned wanted, struct deadline *d) {
    do {
        uint32_t value = read32(bus->base + STATE);
        if ((value & VALID) && (value & mask) == wanted) return true;
    } while (within_deadline(d));
    return false;
}

static bool change_state(struct qup_i2c *bus, unsigned state, struct deadline *d) {
    if (!state_is(bus, 0, 0, d)) return false; /* QUP state-valid timeout */
    write32(bus->base + STATE, state);
    return state_is(bus, 3, state, d);
}

static bool no_error(struct qup_i2c *bus, uint32_t *status) {
    uint32_t value = read32(bus->base + I2C_STATUS);
    if (status) *status = value;
    uint32_t bus_errors = value & BUS_ERRORS;
    uint32_t core = read32(bus->base + ERROR_FLAGS) & CORE_ERRORS;
    if (bus_errors) write32(bus->base + I2C_STATUS, bus_errors);
    if (core) write32(bus->base + ERROR_FLAGS, core);
    return !bus_errors && !core;
}

static bool wait_service(struct qup_i2c *bus, unsigned flag, struct deadline *d, uint32_t *flags) {
    do {
        if (!no_error(bus, 0)) return false;
        *flags = read32(bus->base + OPERATIONAL);
        if (*flags & flag) return true;
    } while (within_deadline(d));
    return false; /* service timeout */
}

static bool reset_engine(struct qup_i2c *bus, struct deadline *d) {
    write32(bus->base + SW_RESET, 1);
    return state_is(bus, 3, RESET, d);
}

bool qup_i2c_init(struct qup_i2c *bus) {
    bus->ready = false;
    struct deadline d = {time_us(), 0};
    if (!reset_engine(bus, &d)) return false;
    uint32_t version = read32(bus->base + HW_VERSION);
    if (!version || version == UINT32_MAX) return false; /* QUP version unavailable */
    uint32_t geometry = read32(bus->base + IO_MODE);
    unsigned output_block = geometry & 3, input_block = (geometry >> 5) & 3;
    if (output_block == 3 || input_block == 3) return false; /* QUP FIFO geometry invalid */
    const unsigned block_bytes[] = {4, 16, 32};
    unsigned output_capacity = block_bytes[output_block] * (2u << ((geometry >> 2) & 7));
    bus->rx_block_bytes = block_bytes[input_block];
    bus->rx_fifo_bytes = bus->rx_block_bytes * (2u << ((geometry >> 7) & 7));
    if (output_capacity < 8 || bus->rx_fifo_bytes < 8) return false; /* QUP FIFO too small */
    /* I2C_CLK_CTL as Linux's i2c-qup.c sets it: high-speed divider 3, and a
     * fast-mode divider from the 19.2 MHz core clock, for a 33%/66% duty
     * cycle above 100 kHz. */
    if (bus->khz <= 100) {
        bus->clock = (3u << 8) | ((19200 / bus->khz) / 2 - 3);
    } else {
        unsigned divider = (19200 / bus->khz - 6) * 2 / 3;
        bus->clock = (divider / 2) << 16 | 3u << 8 | (divider & 0xff);
    }
    write32(bus->base + CONFIG, CORE_CONFIG | NO_INPUT);
    write32(bus->base + MASTER_GEN, 1);
    if (!state_is(bus, I2C_MASTER, I2C_MASTER, &d)) return false; /* QUP I2C master-mode timeout */
    bus->ready = true;
    return true;
}

/* The engine reset and set up for one transfer, and its first message sent:
 * the register pointer, with the value to write in data's second byte when
 * tag sends count = 2 of them. */
static bool start(struct qup_i2c *bus, struct deadline *d, uint8_t address, uint32_t io_mode,
                  uint32_t tag, uint32_t count, uint32_t data) {
    uint32_t flags;
    if (!reset_engine(bus, d)) return false;
    write32(bus->base + CONFIG, CORE_CONFIG | NO_INPUT);
    write32(bus->base + MASTER_GEN, 1);
    if (!state_is(bus, I2C_MASTER, I2C_MASTER, d)) return false;
    write32(bus->base + ERROR_FLAGS, CORE_ERRORS);
    write32(bus->base + I2C_STATUS, BUS_ERRORS);
    write32(bus->base + ERROR_ENABLE, CORE_ERRORS);
    write32(bus->base + MX_OUTPUT, 0);
    write32(bus->base + MX_INPUT, 0);
    write32(bus->base + MX_READ, 0);
    write32(bus->base + IO_MODE, REPACK | io_mode);
    write32(bus->base + MX_WRITE, 4 + count); /* Four command bytes, then the data. */
    if (!change_state(bus, RUN, d)) return false;
    write32(bus->base + CLK_CTL, bus->clock);
    if (!change_state(bus, PAUSE, d)) return false;
    write32(bus->base + OUT_FIFO,
            TAG_START | ((uint32_t)address << 9) | (tag << 16) | (count << 24));
    write32(bus->base + OUT_FIFO, data);
    if (!change_state(bus, RUN, d) || !wait_service(bus, OUT_SERVICE, d, &flags)) return false;
    write32(bus->base + OPERATIONAL, OUT_SERVICE);
    return true;
}

/* STOP sent and the bus idle again; it can stay busy. */
static bool finish(struct qup_i2c *bus, struct deadline *d) {
    do {
        uint32_t status;
        if (!no_error(bus, &status)) return false;
        if (!(status & BUS_ACTIVE)) return change_state(bus, RESET, d);
    } while (within_deadline(d));
    return false;
}

/* Bound recovery separately; a wedged clock or state machine disables use. */
static bool failed(struct qup_i2c *bus) {
    struct deadline d = {time_us(), 0};
    if (!reset_engine(bus, &d)) bus->ready = false;
    return false;
}

static bool receive(struct qup_i2c *bus, struct deadline *d, uint8_t address, uint8_t reg,
                    uint8_t *result, size_t length) {
    size_t input_size = length + 2;
    bool block = input_size > bus->rx_fifo_bytes;
    if (!start(bus, d, address, block ? INPUT_BLOCK : 0, TAG_WRITE, 1, reg) ||
        !change_state(bus, PAUSE, d))
        return false;

    /* Reconfigure counts without resetting the bus between write and read. */
    write32(bus->base + MX_WRITE, RECONFIGURE | 4);
    write32(bus->base + (block ? MX_INPUT : MX_READ), RECONFIGURE | (uint32_t)input_size);
    write32(bus->base + CONFIG, CORE_CONFIG);
    write32(bus->base + OUT_FIFO, TAG_START | (((uint32_t)address * 2 + 1) << 8) |
                                      (TAG_READ_STOP << 16) | ((uint32_t)length << 24));
    if (!change_state(bus, RUN, d)) return false;

    size_t received = 0;
    while (received < input_size) {
        uint32_t flags;
        if (!wait_service(bus, IN_SERVICE, d, &flags)) return false;
        if (flags & OUT_SERVICE) write32(bus->base + OPERATIONAL, OUT_SERVICE);
        write32(bus->base + OPERATIONAL, IN_SERVICE);
        if (block && !(flags & IN_BLOCK_REQUEST)) {
            if (!within_deadline(d)) return false;
            continue;
        }
        size_t available = block ? bus->rx_block_bytes : input_size;
        if (available > input_size - received) available = input_size - received;
        for (size_t offset = 0; offset < available; offset += 4) {
            uint32_t word = read32(bus->base + IN_FIFO);
            /* The first two bytes are QUP protocol tags, not register data. */
            for (size_t byte = offset; byte < offset + 4 && byte < available; ++byte, ++received)
                if (received >= 2) result[received - 2] = (uint8_t)(word >> (byte % 4 * 8));
        }
    }
    return finish(bus, d);
}

bool qup_i2c_read(struct qup_i2c *bus, uint8_t address, uint8_t reg, uint8_t *data, size_t length) {
    if (!bus->ready || length > QUP_I2C_MAX_READ) return false;
    struct deadline d = {time_us(), 0};
    uint8_t result[QUP_I2C_MAX_READ];
    if (!receive(bus, &d, address, reg, result, length)) return failed(bus);
    memcpy(data, result, length);
    return true;
}

bool qup_i2c_write(struct qup_i2c *bus, uint8_t address, uint8_t reg, uint8_t value) {
    if (!bus->ready) return false;
    struct deadline d = {time_us(), 0};
    return (start(bus, &d, address, 0, TAG_WRITE_STOP, 2, reg | (uint32_t)value << 8) &&
            finish(bus, &d)) ||
           failed(bus);
}
