#include "pc.h"
#include "platform.h"

/* A PC's PS/2 keyboard and mouse on its 8042 controller, as BIOS-era PCs,
 * QEMU's PC and the v86 emulator have them, polled into kernel/usb/hid.c's
 * queues, so that they type and point as a USB keyboard and mouse do. The
 * controller's interrupts go off and its translation on, so the keyboard
 * speaks scan code set 1, whose codes are Linux's own for the base keys
 * (0xe0's go through a table; Pause's sequence types Pause). The mouse
 * reports 3-byte packets, or 4 once it says it is an IntelliMouse (sample
 * rates 200, 100, 80, then ID 3), the fourth its wheel. Driven on x86 (v86):
 * x64's PCs type and point through USB.
 * https://wiki.osdev.org/I8042_PS/2_Controller
 * https://wiki.osdev.org/PS/2_Mouse */
enum {
    DATA = 0x60,
    STATUS = 0x64,
    COMMAND = 0x64,
    OUTPUT_FULL = 0x01,
    INPUT_FULL = 0x02,
    FROM_MOUSE = 0x20,
    READ_CONFIG = 0x20,
    WRITE_CONFIG = 0x60,
    DISABLE_MOUSE = 0xa7,
    ENABLE_MOUSE = 0xa8,
    DISABLE_KEYBOARD = 0xad,
    ENABLE_KEYBOARD = 0xae,
    TO_MOUSE = 0xd4,
    CONFIG_INTERRUPTS = 0x03,
    CONFIG_CLOCKS_OFF = 0x30,
    CONFIG_TRANSLATE = 0x40,
    ACK = 0xfa,
    ENABLE_REPORTS = 0xf4,
    SET_DEFAULTS = 0xf6,
    SET_RATE = 0xf3,
    GET_ID = 0xf2,
    WAIT_US = 20000
};

/* 0xe0 codes as Linux key codes. */
static const uint8_t extended_codes[0x5e] = {
    [0x1c] = 96,  [0x1d] = 97,  [0x35] = 98,  [0x37] = 99,  [0x38] = 100, [0x47] = 102,
    [0x48] = 103, [0x49] = 104, [0x4b] = 105, [0x4d] = 106, [0x4f] = 107, [0x50] = 108,
    [0x51] = 109, [0x52] = 110, [0x53] = 111, [0x5b] = 125, [0x5c] = 126, [0x5d] = 127};

static bool running, mouse, wheel, extended;
static unsigned skip, packet_length;
static uint8_t packet[4];

static bool can_write(void) {
    for (uint64_t deadline = time_us() + WAIT_US; x86_inb(STATUS) & INPUT_FULL;)
        if (time_us() > deadline) return false;
    return true;
}

/* A byte to the controller (COMMAND) or past it (DATA). */
static bool put(uint16_t port, uint8_t value) {
    if (!can_write()) return false;
    x86_outb(port, value);
    return true;
}

static int read_data(void) {
    for (uint64_t deadline = time_us() + WAIT_US; !(x86_inb(STATUS) & OUTPUT_FULL);)
        if (time_us() > deadline) return -1;
    return x86_inb(DATA);
}

/* A byte to the keyboard or the mouse, and its acknowledgement. */
static bool send(bool to_mouse, uint8_t byte) {
    return (!to_mouse || put(COMMAND, TO_MOUSE)) && put(DATA, byte) && read_data() == ACK;
}

void ps2_start(void) {
    running = mouse = wheel = extended = false;
    skip = packet_length = 0;
    if (!put(COMMAND, DISABLE_KEYBOARD) || !put(COMMAND, DISABLE_MOUSE)) return;
    for (unsigned i = 0; i < 64 && (x86_inb(STATUS) & OUTPUT_FULL); ++i) (void)x86_inb(DATA);
    int config = put(COMMAND, READ_CONFIG) ? read_data() : -1;
    if (config < 0 || !put(COMMAND, WRITE_CONFIG) ||
        !put(DATA,
             (uint8_t)((config & ~(CONFIG_INTERRUPTS | CONFIG_CLOCKS_OFF)) | CONFIG_TRANSLATE)) ||
        !put(COMMAND, ENABLE_KEYBOARD))
        return;
    (void)send(false, ENABLE_REPORTS);
    mouse = put(COMMAND, ENABLE_MOUSE) && send(true, SET_DEFAULTS);
    if (mouse) {
        static const uint8_t rates[3] = {200, 100, 80};
        bool set = true;
        for (unsigned i = 0; i < 3 && set; ++i) set = send(true, SET_RATE) && send(true, rates[i]);
        wheel = set && send(true, GET_ID) && read_data() == 3;
        mouse = send(true, ENABLE_REPORTS);
    }
    running = true;
}

static void key_byte(uint8_t byte) {
    if (skip) {
        --skip;
        return;
    }
    if (byte == 0xe0) {
        extended = true;
        return;
    }
    if (byte == 0xe1) { /* Pause: e1 1d 45 e1 9d c5, a press alone */
        skip = 5;
        usb_hid_key(119, true);
        usb_hid_key(119, false);
        return;
    }
    if (byte == ACK || byte == 0xfe || !byte || byte == 0xff) return;
    unsigned code = byte & 0x7f;
    uint8_t key = extended ? (code < sizeof(extended_codes) ? extended_codes[code] : 0)
                  : code <= 0x53 || (code >= 0x56 && code <= 0x58) ? (uint8_t)code
                                                                   : 0;
    extended = false;
    if (key) usb_hid_key(key, !(byte & 0x80));
}

static void mouse_byte(uint8_t byte) {
    /* A packet's first byte has bit 3 set: anything else resynchronizes. */
    if (!packet_length && !(byte & 0x08)) return;
    packet[packet_length++] = byte;
    if (packet_length < (wheel ? 4u : 3u)) return;
    packet_length = 0;
    if (packet[0] & 0xc0) return; /* overflowed */
    int32_t dx = (int32_t)packet[1] - ((packet[0] << 4) & 0x100),
            dy = (int32_t)packet[2] - ((packet[0] << 3) & 0x100);
    usb_hid_motion(dx, -dy, wheel ? -(int8_t)packet[3] : 0, packet[0] & 1);
}

void ps2_poll(void) {
    if (!running) return;
    for (unsigned budget = 0; budget < 64; ++budget) {
        uint8_t status = x86_inb(STATUS);
        if (!(status & OUTPUT_FULL)) break;
        uint8_t byte = x86_inb(DATA);
        if (status & FROM_MOUSE) {
            if (mouse) mouse_byte(byte);
        } else {
            key_byte(byte);
        }
    }
}
