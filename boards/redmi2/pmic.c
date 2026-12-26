#include "redmi2.h"
#include "qcom/io.h"

/* The PM8916 PMIC over MSM8916's SPMI arbiter (v2, this processor's
 * execution environment 0), polled, as Linux's spmi-pmic-arb.c runs it: the
 * arbiter's table says which channel serves a peripheral; a channel's
 * command moves one register (or up to four), then its status reports done,
 * failed, denied or dropped. */
enum {
    CORE = 0x0200f000,
    TABLE = 0x800, /* each channel's peripheral, bits 19:8 */
    WRITE = 0x02400000,
    READ = 0x02c00000,
    STRIDE = 0x8000,
    COMMAND = 0,
    CONFIG = 4,
    STATUS = 8,
    WDATA = 0x10,
    RDATA = 0x18,
    READ_COMMAND = 1 << 27,
    DONE = 1,
    FAILED = 2 | 4 | 8, /* failed, denied, dropped */
    TIMEOUT_US = 1000,
    RTC = 0x060,
    RTC_CONTROL = 0x46,
    RTC_ON = 0x80,
    RTC_SECONDS = 0x48, /* 32 bits, low byte first */
};

int redmi2_pmic_channel(unsigned ppid) {
    static uint8_t channels[0x200]; /* + 1, 0 none; the PM8916 is slaves 0 and 1 */
    static bool listed;
    if (!listed) {
        listed = true;
        uint32_t version = read32(CORE);
        if (version < 0x20010000 || version >= 0x30000000) return -1;
        for (unsigned i = REDMI2_PMIC_CHANNELS; i--;) {
            uint32_t entry = read32(CORE + TABLE + 4 * i);
            unsigned at = entry >> 8 & 0xfff;
            if (entry && at < sizeof(channels)) channels[at] = (uint8_t)(i + 1);
        }
    }
    return channels[ppid] - 1;
}

/* A read of up to four registers, the first in the low byte, or a write of one. */
static bool transfer(unsigned ppid, uint8_t reg, unsigned count, uint32_t *value, bool write) {
    int channel = redmi2_pmic_channel(ppid);
    if (channel < 0) return false;
    uintptr_t base = (write ? WRITE : READ) + STRIDE * (unsigned)channel;
    write32(base + CONFIG, 0); /* no completion interrupt */
    if (write) write32(base + WDATA, *value);
    write32(base + COMMAND, (write ? 0 : READ_COMMAND) | (uint32_t)reg << 4 | (count - 1));
    uint32_t status;
    for (uint64_t start = time_us(); !((status = read32(base + STATUS)) & DONE);)
        if (time_us() - start >= TIMEOUT_US) return false;
    if (status & FAILED) return false;
    if (!write) *value = read32(base + RDATA);
    return true;
}

bool redmi2_pmic_read(unsigned ppid, uint8_t reg, uint8_t *value) {
    uint32_t word;
    if (!transfer(ppid, reg, 1, &word, false)) return false;
    *value = (uint8_t)word;
    return true;
}

bool redmi2_pmic_write(unsigned ppid, uint8_t reg, uint8_t value) {
    uint32_t word = value;
    return transfer(ppid, reg, 1, &word, true);
}

/* The PM8916's RTC, laid out as the PM8941's (Linux's rtc-pm8xxx.c, pm8916.dtsi).
 * Android may keep an epoch offset of its own, so the counter is never
 * taken as Unix time. */
bool redmi2_rtc_read(uint32_t *counter) {
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        uint8_t control, low;
        uint32_t seconds;
        if (!redmi2_pmic_read(RTC, RTC_CONTROL, &control) || !(control & RTC_ON) ||
            !transfer(RTC, RTC_SECONDS, 4, &seconds, false) ||
            !redmi2_pmic_read(RTC, RTC_SECONDS, &low))
            return false;
        if (low < (seconds & 255)) continue; /* wrapped between the reads */
        if (!redmi2_pmic_read(RTC, RTC_CONTROL, &control) || !(control & RTC_ON)) return false;
        *counter = seconds;
        return true;
    }
    return false;
}
