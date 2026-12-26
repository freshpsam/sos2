#include "smd.h"
#include "io.h"
#include "wire.h"

/* SMD packet ABI: 20-byte length header, two control halves (20 byte flags or
 * 44 word flags), equal FIFOs with a four-byte full/empty gap. Wire reference:
 * vendor smd.c; the combined FIFO size must be a multiple of 32.
 * All peer-controlled indices and lengths are checked before memory access. */
enum {
    CLOSED = 0,
    OPENING = 1,
    OPENED = 2,
    FLUSHING = 3,
    CLOSING = 4,
    RESET_OPENING = 6,
    HEADER = 20,
    RESERVE = 4
};

static bool remote_open(unsigned state) { return state == OPENED || state == FLUSHING; }

static unsigned wrap(const struct smd_channel *c, unsigned at) {
    return at >= c->size ? at - c->size : at;
}

static unsigned used(const struct smd_channel *c, unsigned head, unsigned tail) {
    return head >= tail ? head - tail : c->size - tail + head;
}

static unsigned index_offset(const struct smd_channel *c, bool head) {
    return c->half - 8 + (head ? 4 : 0);
}

static volatile unsigned char *flag_at(struct smd_channel *c, bool rx, unsigned flag) {
    return c->info + (rx ? c->half : 0) + 4 + flag * (c->words ? 4 : 1);
}

static void flag_set(struct smd_channel *c, bool rx, unsigned flag, unsigned value) {
    volatile unsigned char *p = flag_at(c, rx, flag);
    if (c->words) shared_put(p, value);
    else *p = (unsigned char)value;
}

static void signal(struct smd_channel *c) {
    barrier();
    c->signal(c->context);
}

static void state(struct smd_channel *c, unsigned value) {
    for (unsigned i = 0; i < 3; ++i) flag_set(c, false, i, value == OPENED);
    shared_put(c->info, value);
    flag_set(c, false, 6, 1);
    c->state = value;
    signal(c);
}

void smd_close(struct smd_channel *c) {
    if (c->info) state(c, CLOSED);
    c->failed = true;
}

static int fail(struct smd_channel *c) {
    smd_close(c);
    return SMD_FAILED;
}

static bool span(uintptr_t at, size_t n) { return at && n && n <= UINTPTR_MAX - at; }

/* The channel over its two half records and its FIFOs, if they can hold one. */
static bool layout(struct smd_channel *c, volatile void *info, size_t info_size,
                   volatile void *fifo, size_t fifo_size, void (*notify)(void *), void *context) {
    *c = (struct smd_channel){.failed = true};
    uintptr_t a = (uintptr_t)info, b = (uintptr_t)fifo;
    if ((info_size != 40 && info_size != 88) || !span(a, info_size) || !span(b, fifo_size) ||
        (a & 3) || (b & 3) || !smd_fifo_size_valid(fifo_size) ||
        (a < b + fifo_size && b < a + info_size))
        return false;
    *c = (struct smd_channel){.info = info,
                              .tx = fifo,
                              .rx = (volatile unsigned char *)fifo + fifo_size / 2,
                              .size = (unsigned)(fifo_size / 2),
                              .half = (unsigned)(info_size / 2),
                              .words = info_size == 88,
                              .signal = notify,
                              .context = context};
    return true;
}

static bool refuse(struct smd_channel *c) {
    *c = (struct smd_channel){.failed = true};
    return false;
}

bool smd_open(struct smd_channel *c, volatile void *info, size_t info_size, volatile void *fifo,
              size_t fifo_size, void (*notify)(void *), void *context, uint64_t now) {
    if (!layout(c, info, info_size, fifo, fifo_size, notify, context)) return false;
    /* Never seize a channel with an active local endpoint or invalid remote state. */
    unsigned remote = shared_get(c->info + c->half), local = shared_get(c->info);
    if ((local != CLOSED && local != CLOSING) || remote > RESET_OPENING) return refuse(c);
    c->deadline = now + 2000000;
    c->peer_opening = !remote_open(remote);
    unsigned head = index_offset(c, true), tail = index_offset(c, false);
    /* LK can close a drained channel without clearing its indices. Reset only
     * our producer/consumer; the peer resets its own during the open handshake. */
    const unsigned offsets[] = {head, tail, c->half + head, c->half + tail};
    for (unsigned i = 0; i < 4; ++i) {
        unsigned index = shared_get(c->info + offsets[i]);
        if (index >= c->size || (c->words && (index & 3))) {
            fail(c);
            return false;
        }
    }
    shared_put(c->info + head, 0);
    shared_put(c->info + c->half + tail, 0);
    for (unsigned i = 3; i <= 5; ++i) flag_set(c, false, i, 0);
    flag_set(c, false, 7, 0); /* Request notifications when the remote frees space. */
    state(c, OPENING);
    return true;
}

bool smd_adopt_idle(struct smd_channel *c, volatile void *info, size_t info_size,
                    volatile void *fifo, size_t fifo_size, void (*notify)(void *), void *context) {
    if (!layout(c, info, info_size, fifo, fifo_size, notify, context)) return false;
    volatile unsigned char *remote = c->info + c->half;
    unsigned head = index_offset(c, true), tail = index_offset(c, false);
    c->state = OPENED;
    c->head = shared_get(c->info + head);
    c->tail = shared_get(remote + tail);
    if (shared_get(c->info) != OPENED || shared_get(remote) != OPENED || c->head >= c->size ||
        c->tail >= c->size || (c->words && ((c->head | c->tail) & 3)) ||
        shared_get(c->info + tail) != c->head || shared_get(remote + head) != c->tail)
        return refuse(c);
    barrier();
    if (shared_get(c->info + head) != c->head || shared_get(remote + tail) != c->tail ||
        shared_get(c->info + tail) != c->head || shared_get(remote + head) != c->tail)
        return refuse(c);
    return true;
}

int smd_poll(struct smd_channel *c, uint64_t now) {
    if (c->failed) return SMD_FAILED;
    unsigned head = index_offset(c, true), tail = index_offset(c, false);
    unsigned remote = shared_get(c->info + c->half);
    if (shared_get(c->info) != c->state || remote > RESET_OPENING ||
        shared_get(c->info + head) != c->head || shared_get(c->info + c->half + tail) != c->tail ||
        shared_get(c->info + tail) >= c->size || shared_get(c->info + c->half + head) >= c->size)
        return fail(c);
    if (c->words && ((shared_get(c->info + tail) | shared_get(c->info + c->half + head)) & 3))
        return fail(c);
    flag_set(c, true, 6, 0);
    /* A new peer can open and publish its first packet between polls. Stock
     * SMD accepts that OPENED transition without requiring an empty RX FIFO.
     * An inherited OPENED state alone still cannot establish a fresh session. */
    if (c->state == OPENING && !remote_open(remote)) c->peer_opening = true;
    /* OPENING alone is not an acknowledgement. Stock stays OPENING until
     * the peer publishes OPENED; a closing/reset handoff can settle meanwhile. */
    if (c->state == OPENING && remote == OPENED && !shared_get(c->info + tail) &&
        (!shared_get(c->info + c->half + head) || c->peer_opening))
        state(c, OPENED);
    /* A peer that waits in OPENING for ours to open first, as the Nexus 5's
     * audio DSP does: ours opens, as mainline's qcom_smd_channel_open opens
     * it, and the peer follows within the open's deadline. */
    if (c->state == OPENING && remote == OPENING && !shared_get(c->info + tail) &&
        !shared_get(c->info + c->half + head))
        state(c, OPENED);
    if (c->state == OPENED && remote == OPENING && c->deadline) {
        if (now >= c->deadline) return fail(c);
        return SMD_AGAIN;
    }
    if (c->state == OPENED) {
        if (!remote_open(remote)) return fail(c);
        c->deadline = 0;
        return SMD_OK;
    }
    if (!c->deadline || now >= c->deadline) return fail(c);
    return SMD_AGAIN;
}

static void copy_out(struct smd_channel *c, unsigned at, const unsigned char *data, unsigned n) {
    for (unsigned i = 0; i < n; i += c->words ? 4 : 1) {
        volatile unsigned char *to = c->tx + wrap(c, at + i);
        if (c->words) *(volatile uint32_t *)to = le32(data + i);
        else *to = data[i];
    }
}

static void copy_in(struct smd_channel *c, unsigned at, unsigned char *data, unsigned n) {
    for (unsigned i = 0; i < n; i += c->words ? 4 : 1) {
        const volatile unsigned char *from = c->rx + wrap(c, at + i);
        if (c->words) put32(data + i, *(const volatile uint32_t *)from);
        else data[i] = *from;
    }
}

int smd_send(struct smd_channel *c, const void *data, unsigned n, uint64_t now) {
    if (!n || n > SMD_PACKET_MAX || n + HEADER + RESERVE > c->size || (c->words && n % 4))
        return SMD_INVALID;
    int status = smd_poll(c, now);
    if (status != SMD_OK) return status;
    unsigned tail = shared_get(c->info + index_offset(c, false));
    /* Snapshot again before using a value the remote may change asynchronously. */
    if (tail >= c->size || (c->words && tail % 4)) return fail(c);
    unsigned free = c->size - used(c, c->head, tail),
             available = free < RESERVE ? 0 : free - RESERVE;
    if (available < n + HEADER) return SMD_AGAIN;
    unsigned char header[HEADER] = {0};
    put32(header, n);
    copy_out(c, c->head, header, HEADER);
    copy_out(c, c->head + HEADER, data, n);
    if (!remote_open(shared_get(c->info + c->half))) return fail(c);
    flag_set(c, false, 5, 0);
    c->head = wrap(c, c->head + HEADER + n);
    shared_put(c->info + index_offset(c, true), c->head);
    flag_set(c, false, 4, 1);
    signal(c);
    return SMD_OK;
}

int smd_receive(struct smd_channel *c, void *data, unsigned capacity, unsigned *size,
                uint64_t now) {
    *size = 0;
    int status = smd_poll(c, now);
    if (status != SMD_OK) return status;
    unsigned head = shared_get(c->info + c->half + index_offset(c, true));
    if (head >= c->size || (c->words && head % 4)) return fail(c);
    unsigned available = used(c, head, c->tail);
    if (available < HEADER) return SMD_AGAIN;
    unsigned char header[4];
    copy_in(c, c->tail, header, 4);
    uint32_t n = le32(header);
    if (!n || n > SMD_PACKET_MAX || n + HEADER + RESERVE > c->size || (c->words && n % 4))
        return fail(c);
    if (n > capacity) return SMD_INVALID;
    if (available < n + HEADER) return SMD_AGAIN;
    copy_in(c, c->tail + HEADER, data, n);
    if (!remote_open(shared_get(c->info + c->half))) return fail(c);
    c->tail = wrap(c, c->tail + HEADER + n);
    flag_set(c, true, 4, 0);
    shared_put(c->info + c->half + index_offset(c, false), c->tail);
    flag_set(c, true, 5, 1);
    barrier();
    volatile unsigned char *quiet = flag_at(c, true, 7);
    if (!(c->words ? shared_get(quiet) : *quiet)) signal(c);
    *size = n;
    return SMD_OK;
}
