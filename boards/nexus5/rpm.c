#include "nexus5.h"
#include "platform.h"

/* Requests to the RPM, the processor that owns MSM8974's shared rails, as
 * the stock kernel sends them (arch/arm/mach-msm/rpm-smd.c over smd.c's
 * channel "rpm_requests"). The channel's records and FIFOs lie in the RPM's
 * message RAM: the apps side sends on half 0 and the FIFOs' first half,
 * receives on the others, and rings the RPM through bit 0 of APCS's IPC
 * register. The records are words, as the RPM reads them. The bootloader
 * leaves its half closed and the RPM's opening.
 *
 * A request is an SMD packet (a 20-byte header whose first word is the
 * length, then the message): the "req" service header, a message header
 * (an id, the active set, a resource type and id), then key-value pairs.
 * The RPM answers each with an ack carrying the id, and an "err" pair if it
 * refused. Polled, on CPU 0. */
enum {
    EDGE_RPM = 15,
    /* A half-channel's words. */
    H_STATE = 0,
    H_DSR,
    H_CTS,
    H_CD,
    H_RI,
    H_HEAD_FLAG,
    H_TAIL_FLAG,
    H_STATE_FLAG,
    H_BLOCK_READ,
    H_TAIL,
    H_HEAD,
    H_WORDS,
    CLOSED = 0,
    OPENING = 1,
    OPENED = 2,
    CLOSING = 4,
    PACKET_HEADER = 20,
    FULL_RESERVE = 4,
    REQUEST_SERVICE = 0x716572, /* "req" */
    ACTIVE_SET = 0,
    ACK_WORDS = 5, /* service, length after these two words, resource, message length, id */
    WAIT_US = 20000,
};

static struct {
    uintptr_t send, receive;           /* half-channel records */
    uintptr_t send_fifo, receive_fifo; /* each fifo_size bytes */
    uint32_t fifo_size;
    uint32_t next_id;
    bool open, failed;
} rpm;

static uint32_t half(uintptr_t record, unsigned word) { return mmio_read32(record + 4 * word); }
static void set_half(uintptr_t record, unsigned word, uint32_t value) {
    write32(record + 4 * word, value);
}

static void ring(void) { nexus5_ring(0); }

/* The flags the RPM raised in its record, seen. */
static void clear_flags(void) {
    set_half(rpm.receive, H_HEAD_FLAG, 0);
    set_half(rpm.send, H_TAIL_FLAG, 0);
    set_half(rpm.receive, H_STATE_FLAG, 0);
}

static void set_state(uint32_t state) {
    uint32_t signals = state == OPENED;
    set_half(rpm.send, H_DSR, signals);
    set_half(rpm.send, H_CTS, signals);
    set_half(rpm.send, H_CD, signals);
    set_half(rpm.send, H_STATE, state);
    set_half(rpm.send, H_STATE_FLAG, 1);
    ring();
}

static bool find_channel(void) {
    struct nexus5_smem_channel c;
    if (!nexus5_smem_channel("rpm_requests", EDGE_RPM, &c) || c.records_size < 2 * 4 * H_WORDS ||
        c.fifo_size < 256 || c.fifo_size & (c.fifo_size - 1))
        return false;
    rpm.send = c.records;
    rpm.receive = c.records + 4 * H_WORDS;
    rpm.fifo_size = c.fifo_size / 2;
    rpm.send_fifo = c.fifo;
    rpm.receive_fifo = c.fifo + rpm.fifo_size;
    return true;
}

/* As smd.c opens a channel: from closed, both FIFOs empty and our half
 * opening; once the RPM's half is open, ours too. */
static bool open_channel(void) {
    if (rpm.open) return true;
    if (rpm.failed || !find_channel()) {
        rpm.failed = true;
        return false;
    }
    uint32_t mine = half(rpm.send, H_STATE);
    if (mine == CLOSED || mine == CLOSING) {
        set_half(rpm.receive, H_TAIL, 0);
        set_half(rpm.send, H_HEAD, 0);
        set_half(rpm.send, H_BLOCK_READ, 0);
        set_state(OPENING);
    } else if (mine != OPENING && mine != OPENED) {
        rpm.failed = true;
        return false;
    }
    for (uint64_t start = time_us(); half(rpm.receive, H_STATE) != OPENED;)
        if (time_us() - start >= WAIT_US) {
            rpm.failed = true;
            return false;
        }
    clear_flags();
    if (half(rpm.send, H_STATE) != OPENED) set_state(OPENED);
    /* Acks an earlier session left unread would answer this one's ids, which
     * start at 1 again. */
    set_half(rpm.receive, H_TAIL, half(rpm.receive, H_HEAD) & (rpm.fifo_size - 1));
    rpm.open = true;
    rpm.next_id = 1;
    return true;
}

static void put_words(uintptr_t fifo, uint32_t *at, const uint32_t *words, unsigned count) {
    for (unsigned i = 0; i < count; ++i) {
        write32(fifo + *at, words[i]);
        *at = (*at + 4) & (rpm.fifo_size - 1);
    }
}

static bool send_packet(const uint32_t *words, unsigned count) {
    uint32_t bytes = 4 * count, head = half(rpm.send, H_HEAD), tail = half(rpm.send, H_TAIL);
    uint32_t used = (head - tail) & (rpm.fifo_size - 1);
    if (head & 3 || head >= rpm.fifo_size ||
        used + FULL_RESERVE + PACKET_HEADER + bytes > rpm.fifo_size)
        return false;
    const uint32_t header[PACKET_HEADER / 4] = {bytes};
    put_words(rpm.send_fifo, &head, header, PACKET_HEADER / 4);
    put_words(rpm.send_fifo, &head, words, count);
    set_half(rpm.send, H_HEAD, head);
    set_half(rpm.send, H_HEAD_FLAG, 1);
    ring();
    return true;
}

/* The next packet's first words, consumed whole; 0 if none has arrived,
 * else its length in bytes. */
static uint32_t receive_packet(uint32_t *words, unsigned count) {
    uint32_t head = half(rpm.receive, H_HEAD), tail = half(rpm.receive, H_TAIL);
    barrier();
    if ((head & 3) || head >= rpm.fifo_size || (tail & 3) || tail >= rpm.fifo_size) return 0;
    uint32_t ready = (head - tail) & (rpm.fifo_size - 1);
    if (ready < PACKET_HEADER) return 0;
    uint32_t bytes = mmio_read32(rpm.receive_fifo + tail);
    if (!bytes || bytes & 3 || bytes > ready - PACKET_HEADER) return 0;
    uint32_t at = (tail + PACKET_HEADER) & (rpm.fifo_size - 1);
    for (unsigned i = 0; i < bytes / 4; ++i) {
        uint32_t word = mmio_read32(rpm.receive_fifo + at);
        if (i < count) words[i] = word;
        at = (at + 4) & (rpm.fifo_size - 1);
    }
    barrier();
    set_half(rpm.receive, H_TAIL, at);
    set_half(rpm.receive, H_TAIL_FLAG, 1);
    ring();
    return bytes;
}

/* One active-set request for a resource: count (1 to 4) 4-byte key-value
 * pairs, acknowledged without error. */
bool nexus5_rpm_request(uint32_t type, uint32_t id, unsigned count, const uint32_t (*pairs)[2]) {
    if (!open_channel()) return false;
    uint32_t message_id = rpm.next_id++;
    uint32_t message[7 + 3 * 4] = {
        REQUEST_SERVICE, 20 + count * 12, message_id, ACTIVE_SET, type, id, count * 12};
    for (unsigned i = 0; i < count; ++i) {
        message[7 + 3 * i] = pairs[i][0];
        message[8 + 3 * i] = 4;
        message[9 + 3 * i] = pairs[i][1];
    }
    if (!send_packet(message, 7 + 3 * count)) return false;
    for (uint64_t start = time_us(); time_us() - start < WAIT_US;) {
        uint32_t ack[ACK_WORDS] = {0};
        uint32_t bytes = receive_packet(ack, ACK_WORDS);
        if (!bytes) continue;
        clear_flags();
        if (bytes < 4 * ACK_WORDS || ack[0] != REQUEST_SERVICE || ack[2] != FOURCC("msg#") ||
            ack[3] != 4 || ack[4] != message_id)
            continue;
        /* An ack's length past its first two words is 12 without an error. */
        return ack[1] == 12;
    }
    return false;
}

bool nexus5_rpm_clock(uint32_t type, uint32_t id, uint32_t khz) {
    const uint32_t pair[1][2] = {{FOURCC("KHz\0"), khz}};
    return nexus5_rpm_request(type, id, 1, pair);
}

bool nexus5_rpm_corner(uint32_t type, uint32_t id, unsigned corner) {
    const uint32_t pairs[2][2] = {{FOURCC("swen"), 1}, {FOURCC("corn"), corner - 1}};
    return nexus5_rpm_request(type, id, 2, pairs);
}
