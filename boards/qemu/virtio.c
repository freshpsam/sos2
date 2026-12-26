#include "virtio.h"
#include "platform.h"

enum {
    MAGIC = 0x00, VERSION = 0x04, KIND = 0x08,
    OFFERED = 0x10, OFFERED_WORD = 0x14, ACCEPTED = 0x20, ACCEPTED_WORD = 0x24,
    QUEUE = 0x30, QUEUE_LIMIT = 0x34, QUEUE_SIZE = 0x38, QUEUE_READY = 0x44, NOTIFY = 0x50,
    STATUS = 0x70, DESCRIPTORS = 0x80, AVAILABLE = 0x90, USED = 0xa0, GENERATION = 0xfc,
    /* STATUS: ACKNOWLEDGE and DRIVER, FEATURES_OK, DRIVER_OK. */
    FOUND = 3, AGREED = FOUND | 8, RUNNING = AGREED | 4,
    MORE = 1, WRITTEN = 2, /* a descriptor's flags */
    NO_INTERRUPT = 1,
    RESET_US = 100000
};

static void reg(uintptr_t device, unsigned at, uint32_t value) {
    barrier();
    mmio_write32(device + at, value);
    barrier();
}

static void address(uintptr_t device, unsigned at, const volatile void *p) {
    uint64_t value = (uintptr_t)p;
    reg(device, at, (uint32_t)value);
    reg(device, at + 4, (uint32_t)(value >> 32));
}

uintptr_t virtio_find(const struct platform_devices *devices, unsigned kind, unsigned index) {
    for (size_t i = 0; i < devices->virtio_count; ++i) {
        uintptr_t at = devices->virtio[i];
        if (mmio_read32(at + MAGIC) == 0x74726976 && mmio_read32(at + VERSION) == 2 &&
            mmio_read32(at + KIND) == kind && !index--)
            return at;
    }
    return 0;
}

bool virtio_start(uintptr_t device, uint32_t wanted, uint32_t *offered) {
    reg(device, STATUS, 0);
    for (uint64_t start = time_us(); mmio_read32(device + STATUS);)
        if (time_us() - start >= RESET_US) return false;
    reg(device, STATUS, FOUND);
    reg(device, OFFERED_WORD, 1);
    if (!(mmio_read32(device + OFFERED) & 1)) return false; /* VIRTIO_F_VERSION_1 */
    reg(device, OFFERED_WORD, 0);
    uint32_t features = mmio_read32(device + OFFERED);
    if (offered) *offered = features;
    reg(device, ACCEPTED_WORD, 0);
    reg(device, ACCEPTED, features & wanted);
    reg(device, ACCEPTED_WORD, 1);
    reg(device, ACCEPTED, 1);
    reg(device, STATUS, AGREED);
    return mmio_read32(device + STATUS) == AGREED;
}

bool virtio_queue_init(struct virtio_queue *q, uintptr_t device, unsigned number, unsigned size) {
    reg(device, QUEUE, number);
    if (mmio_read32(device + QUEUE_READY) || mmio_read32(device + QUEUE_LIMIT) < size) return false;
    memset(q, 0, sizeof(*q));
    q->device = device;
    q->number = number;
    q->size = size;
    q->avail.flags = NO_INTERRUPT;
    reg(device, QUEUE_SIZE, size);
    address(device, DESCRIPTORS, q->desc);
    address(device, AVAILABLE, &q->avail);
    address(device, USED, &q->used);
    reg(device, QUEUE_READY, 1);
    return true;
}

bool virtio_run(uintptr_t device) {
    reg(device, STATUS, RUNNING);
    return virtio_running(device);
}

bool virtio_running(uintptr_t device) { return mmio_read32(device + STATUS) == RUNNING; }

void virtio_stop(uintptr_t *device) {
    if (*device) reg(*device, STATUS, 0);
    *device = 0;
}

bool virtio_config(uintptr_t device, unsigned at, void *out, unsigned size) {
    uint32_t words[8];
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        uint32_t generation = mmio_read32(device + GENERATION);
        for (unsigned i = 0; i < size; i += size % 4 ? 1 : 4)
            if (size % 4) ((uint8_t *)words)[i] = mmio_read8(device + VIRTIO_CONFIG + at + i);
            else words[i / 4] = mmio_read32(device + VIRTIO_CONFIG + at + i);
        if (mmio_read32(device + GENERATION) != generation) continue;
        memcpy(out, words, size);
        return true;
    }
    return false;
}

void virtio_offer(struct virtio_queue *q, unsigned first, const struct virtio_part *parts,
                  unsigned count) {
    for (unsigned i = 0, at = first; i < count; ++i, ++at) {
        q->desc[at].address = (uintptr_t)parts[i].data;
        q->desc[at].length = parts[i].bytes;
        q->desc[at].flags = (parts[i].written ? WRITTEN : 0) | (i + 1 < count ? MORE : 0);
        q->desc[at].next = (uint16_t)(at + 1);
    }
    q->offered[first] = true;
    q->avail.ring[q->avail.index % q->size] = (uint16_t)first;
    barrier();
    ++q->avail.index;
}

void virtio_kick(struct virtio_queue *q) { reg(q->device, NOTIFY, q->number); }

int virtio_take(struct virtio_queue *q, uint32_t *written) {
    uint16_t pending = (uint16_t)(q->used.index - q->seen);
    if (!pending) return virtio_running(q->device) ? VIRTIO_NONE : VIRTIO_BROKEN;
    barrier();
    uint32_t id = q->used.ring[q->seen % q->size].id;
    *written = q->used.ring[q->seen % q->size].length;
    if (pending > q->size || id >= q->size || !q->offered[id]) return VIRTIO_BROKEN;
    /* Given back twice, it would pass for the same buffers offered again. */
    for (unsigned i = 1; i < pending; ++i)
        if (q->used.ring[(uint16_t)(q->seen + i) % q->size].id == id) return VIRTIO_BROKEN;
    ++q->seen;
    q->offered[id] = false;
    return (int)id;
}

void virtio_ask(struct virtio_queue *q, const struct virtio_part *parts, unsigned count) {
    virtio_offer(q, 0, parts, count);
    virtio_kick(q);
    q->asked_at = time_us();
}

int virtio_answered(struct virtio_queue *q, uint32_t written, uint32_t timeout_us) {
    /* The time first: an answer that came meanwhile still counts. */
    bool late = time_us() - q->asked_at >= timeout_us;
    uint32_t got;
    int id = virtio_take(q, &got);
    if (id == VIRTIO_NONE && !late) return 0;
    return id == 0 && got == written ? 1 : -1;
}
