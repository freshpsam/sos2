#include "virtio_gpu.h"
#include "platform.h"
#include "user_abi.h"
#include "board.h"
#include "display.h"

/* Virtio 1.2 sections 4.2 and 5.7: modern MMIO, split queues, one command in
 * flight, without fences, indirect descriptors or event-index. The 2D
 * commands alone: the device shows what the CPU drew.
 * https://docs.oasis-open.org/virtio/virtio/v1.2/virtio-v1.2.html
 * Static BSS is identity mapped and uncached on SOS2, before and after vm_init,
 * and all DMA storage is static. */
enum {
    QUEUE_SIZE = 8,
    TIMEOUT_US = 1000000,
    POLL_LIMIT = 100000,
    GET_DISPLAY_INFO = 0x100,
    CREATE_2D = 0x101,
    SET_SCANOUT = 0x103,
    FLUSH = 0x104,
    TRANSFER = 0x105,
    ATTACH = 0x106,
    OK_NODATA = 0x1100,
    OK_DISPLAY_INFO = 0x1101
};

struct descriptor {
    uint64_t address;
    uint32_t length;
    uint16_t flags, next;
};

struct queue {
    struct descriptor desc[QUEUE_SIZE] __attribute__((aligned(16)));

    volatile struct {
        uint16_t flags, index, ring[QUEUE_SIZE];
    } avail __attribute__((aligned(16)));

    volatile struct {
        uint16_t flags, index;

        struct {
            uint32_t id, length;
        } ring[QUEUE_SIZE];
    } used __attribute__((aligned(16)));
};

struct header {
    uint32_t type, flags;
    uint64_t fence;
    uint32_t context;
    uint8_t ring, pad[3];
};

struct rect {
    uint32_t x, y, width, height;
};

union request {
    struct header header;

    struct {
        struct header h;
        uint32_t id, format, width, height;
    } create;

    struct {
        struct header h;
        uint32_t id, entries;
        uint64_t address;
        uint32_t bytes, pad;
    } attach;

    struct {
        struct header h;
        struct rect rect;
        uint32_t scanout, id;
    } scanout;

    struct {
        struct header h;
        struct rect rect;
        uint64_t offset;
        uint32_t id, pad;
    } transfer;

    struct {
        struct header h;
        struct rect rect;
        uint32_t id, pad;
    } flush;
};

struct display_info {
    struct header h;

    struct {
        struct rect rect;
        uint32_t enabled, flags;
    } modes[16];
};

union reply {
    struct header h;
    struct display_info display;
};

_Static_assert(sizeof(struct header) == 24, "GPU control header ABI");
_Static_assert(sizeof(struct display_info) == 408, "GPU display-info ABI");
_Static_assert(sizeof(((union request *)0)->transfer) == 56, "GPU transfer ABI");
static struct queue queues[2];
static union request request __attribute__((aligned(16)));
static volatile union reply response __attribute__((aligned(16)));
/* The scanout is the display's window's own pixels, as many as the desktop
 * composes (SOS2_DESKTOP_PIXELS) where the scaler draws them
 * (gfx_scanout_fits), which the desktop draws at as on the phones
 * (kernel/protection/page_host.c). At sos2.scale=1, or in a larger window,
 * it is the desktop itself: as wide as the window is shaped
 * (display_screen_width), and SCREEN_HEIGHT tall. */
static uint32_t screen_width, screen_height;
static uint32_t shadow[SOS2_DESKTOP_PIXELS] __attribute__((aligned(4096)));
static uint32_t backing[SOS2_DESKTOP_PIXELS] __attribute__((aligned(4096)));
static uintptr_t device;
static bool online, busy, attempted;
static uint16_t completed;
static uint64_t submitted_at;
static unsigned polls, expected_type, expected_bytes, scanout, scanout_count;

static enum { IDLE, UPLOADING, FLUSHING, DISPLAY_INFO } phase;
static struct rect pending, frame;
/* The first failure. */
static const char *error;

static void reg(unsigned offset, uint32_t value) {
    barrier();
    mmio_write32(device + offset, value);
    barrier();
}

static void address(unsigned offset, const void *p) {
    uint64_t value = (uintptr_t)p;
    reg(offset, (uint32_t)value);
    reg(offset + 4, (uint32_t)(value >> 32));
}

static bool reset(void) {
    reg(0x70, 0);
    uint64_t start = time_us();
    for (unsigned i = 0; i < POLL_LIMIT; ++i) {
        if (!mmio_read32(device + 0x70)) return true;
        if (time_us() - start >= TIMEOUT_US) break;
    }
    return false;
}

/* Offline until reboot (virtio_gpu_init runs once). */
static bool virtio_gpu_stop(void) {
    online = false;
    busy = false;
    phase = IDLE;
    pending = (struct rect){0};
    return !device || reset();
}

static bool fail(const char *reason) {
    if (!error) error = reason;
    (void)virtio_gpu_stop();
    return false;
}

static bool queue_init(unsigned index) {
    struct queue *q = &queues[index];
    reg(0x30, index);
    if (mmio_read32(device + 0x44) || mmio_read32(device + 0x34) < QUEUE_SIZE)
        return fail("invalid queue configuration");
    memset(q, 0, sizeof(*q));
    q->avail.flags = 1;
    reg(0x38, QUEUE_SIZE);
    address(0x80, q->desc);
    address(0x90, (const void *)&q->avail);
    address(0xa0, (const void *)&q->used);
    reg(0x44, 1);
    return true;
}

static bool submit(unsigned type, unsigned bytes, unsigned reply_type, unsigned reply_bytes) {
    if (busy || !device) return fail("invalid submission state");
    if (mmio_read32(device + 0x70) != 15) return fail("device needs reset");
    /* No command is fenced: QEMU processes each command before answering it,
     * so an upload has left guest memory once its reply is here. */
    request.header = (struct header){.type = type};
    memset((void *)&response, 0, sizeof(response));
    struct queue *q = &queues[0];
    q->desc[0] = (struct descriptor){(uintptr_t)&request, bytes, 1, 1};
    q->desc[1] = (struct descriptor){(uintptr_t)&response, reply_bytes, 2, 0};
    expected_type = reply_type;
    expected_bytes = reply_bytes;
    submitted_at = time_us();
    polls = 0;
    busy = true;
    q->avail.ring[q->avail.index % QUEUE_SIZE] = 0;
    barrier();
    ++q->avail.index;
    barrier();
    reg(0x50, 0);
    return true;
}

/* 0: pending, 1: validated completion, -1: failure. Never spin at runtime. */
static int complete(void) {
    struct queue *q = &queues[0];
    uint16_t end = q->used.index;
    barrier();
    if (mmio_read32(device + 0x70) != 15) {
        fail("device needs reset");
        return -1;
    }
    if (end == completed) {
        if (++polls >= POLL_LIMIT || time_us() - submitted_at >= TIMEOUT_US) {
            fail("command timeout");
            return -1;
        }
        return 0;
    }
    if ((uint16_t)(end - completed) != 1 || q->used.ring[completed % QUEUE_SIZE].id ||
        q->used.ring[completed % QUEUE_SIZE].length != expected_bytes ||
        response.h.type != expected_type || response.h.flags || response.h.fence ||
        response.h.context || response.h.ring) {
        fail("invalid command completion");
        return -1;
    }
    ++completed;
    busy = false;
    reg(0x64, mmio_read32(device + 0x60) & 3);
    return 1;
}

static bool synchronous(unsigned type, unsigned bytes, unsigned reply_type, unsigned reply_bytes) {
    if (!submit(type, bytes, reply_type, reply_bytes)) return false;
    int result;
    do {
        result = complete();
    } while (!result);
    return result > 0;
}

#define COMMAND(type, member) \
    synchronous(type, sizeof(request.member), OK_NODATA, sizeof(struct header))

static void merge(struct rect *r, struct rect add) {
    if (!add.width || !add.height) return;
    if (!r->width) {
        *r = add;
        return;
    }
    unsigned right = r->x + r->width, bottom = r->y + r->height;
    if (add.x + add.width > right) right = add.x + add.width;
    if (add.y + add.height > bottom) bottom = add.y + add.height;
    if (add.x < r->x) r->x = add.x;
    if (add.y < r->y) r->y = add.y;
    r->width = right - r->x;
    r->height = bottom - r->y;
}

/* Sends frame's pixels in backing to the host. */
static bool transfer(bool wait) {
    request.transfer.rect = frame;
    request.transfer.offset = ((uint64_t)frame.y * screen_width + frame.x) * 4;
    request.transfer.id = 1;
    request.transfer.pad = 0;
    return wait ? COMMAND(TRANSFER, transfer)
                : submit(TRANSFER, sizeof(request.transfer), OK_NODATA, sizeof(struct header));
}

/* Shows frame of what the host holds. */
static bool flush(bool wait) {
    request.flush.rect = frame;
    request.flush.id = 1;
    request.flush.pad = 0;
    return wait ? COMMAND(FLUSH, flush)
                : submit(FLUSH, sizeof(request.flush), OK_NODATA, sizeof(struct header));
}

bool virtio_gpu_init(const struct platform_devices *devices, struct framebuffer *out) {
    /* One attempt per boot. Never reassign DMA storage after an uncertain reset. */
    if (!devices || !out || attempted) return false;
    attempted = true;
    for (size_t i = 0; i < devices->virtio_count; ++i) {
        uintptr_t p = devices->virtio[i];
        if (mmio_read32(p) == 0x74726976 && mmio_read32(p + 8) == 16) {
            if (device) return fail("multiple GPU devices");
            device = p;
        }
    }
    if (!device) return false;
    if (mmio_read32(device + 4) != 2) return fail("modern MMIO required");
    if (!reset()) return fail("reset was not acknowledged");
    reg(0x70, 3);
    reg(0x14, 1);
    if (!(mmio_read32(device + 0x10) & 1)) return fail("modern feature missing");
    /* VIRTIO_F_VERSION_1 alone: none of the device's own features. */
    reg(0x24, 0);
    reg(0x20, 0);
    reg(0x24, 1);
    reg(0x20, 1);
    reg(0x70, 11);
    if (mmio_read32(device + 0x70) != 11) return fail("features rejected");
    if (!queue_init(0) || !queue_init(1)) return false;
    bool stable = false;
    for (unsigned i = 0; i < 4; ++i) {
        unsigned generation = mmio_read32(device + 0xfc);
        scanout_count = mmio_read32(device + 0x108);
        if (generation == mmio_read32(device + 0xfc)) {
            stable = true;
            break;
        }
    }
    if (!stable || !scanout_count || scanout_count > 16) return fail("invalid scanout count");
    reg(0x70, 15);
    if (!synchronous(GET_DISPLAY_INFO, sizeof(struct header), OK_DISPLAY_INFO,
                     sizeof(response.display)))
        return false;
    for (scanout = 0; scanout < scanout_count; ++scanout)
        if (response.display.modes[scanout].enabled) break;
    if (scanout == scanout_count) return fail("no connected display");
    uint32_t window_width = response.display.modes[scanout].rect.width,
             window_height = response.display.modes[scanout].rect.height;
    if (display_scale(devices->bootargs) > 1000 && window_height >= SCREEN_HEIGHT &&
        window_width >= USER_SURFACE_WIDTH_MIN && gfx_scanout_fits(window_width, window_height) &&
        (uint64_t)window_width * window_height <= SOS2_DESKTOP_PIXELS) {
        screen_width = window_width;
        screen_height = window_height;
    } else {
        screen_width = display_screen_width(window_width, window_height);
        screen_height = SCREEN_HEIGHT;
    }
    frame = (struct rect){0, 0, screen_width, screen_height};
    request.create.id = 1;
    request.create.format = 2; /* B8G8R8X8_UNORM */
    request.create.width = screen_width;
    request.create.height = screen_height;
    if (!COMMAND(CREATE_2D, create)) return false;
    request.attach.id = 1;
    request.attach.entries = 1;
    request.attach.address = (uintptr_t)backing;
    request.attach.bytes = screen_width * screen_height * 4;
    request.attach.pad = 0;
    if (!COMMAND(ATTACH, attach) || !transfer(true)) return false;
    request.scanout.rect = frame;
    request.scanout.scanout = scanout;
    request.scanout.id = 1;
    if (!COMMAND(SET_SCANOUT, scanout) || !flush(true)) return false;
    *out = (struct framebuffer){.pixels = shadow,
                                .width = screen_width,
                                .height = screen_height,
                                .stride = screen_width * 4,
                                .format = PIXEL_XRGB8888};
    online = true;
    phase = IDLE;
    pending = frame;
    return true;
}

void virtio_gpu_damage(unsigned x, unsigned y, unsigned width, unsigned height) {
    if (!online || !width || !height || x >= screen_width || y >= screen_height) return;
    if (width > screen_width - x) width = screen_width - x;
    if (height > screen_height - y) height = screen_height - y;
    merge(&pending, (struct rect){x, y, width, height});
}

void virtio_gpu_poll(void) {
    if (!online) return;
    if (busy) {
        if (complete() <= 0) return;
        if (phase == UPLOADING) {
            phase = FLUSHING;
            (void)flush(false);
            return;
        }
        if (phase == DISPLAY_INFO) {
            if (!response.display.modes[scanout].enabled) {
                fail("display disconnected");
                return;
            }
            pending = (struct rect){0, 0, screen_width, screen_height};
        }
        phase = IDLE;
    }
    if (mmio_read32(device + 0x70) != 15) {
        fail("device needs reset");
        return;
    }
    if (mmio_read32(device + 0x100) & 1) {
        reg(0x104, 1);
        phase = DISPLAY_INFO;
        (void)submit(GET_DISPLAY_INFO, sizeof(struct header), OK_DISPLAY_INFO,
                     sizeof(response.display));
        return;
    }
    if (!pending.width) return;
    frame = pending;
    pending = (struct rect){0};
    /* Snapshot only after the preceding flush completed. New paints accumulate
     * in shadow/pending while the host owns backing. */
    for (unsigned y = frame.y; y < frame.y + frame.height; ++y)
        memcpy(backing + y * screen_width + frame.x, shadow + y * screen_width + frame.x,
               frame.width * 4);
    phase = UPLOADING;
    (void)transfer(false);
}

bool virtio_gpu_sync(void) {
    /* Terminal drain only (panic). */
    for (unsigned i = 0; i < POLL_LIMIT && online; ++i) {
        virtio_gpu_poll();
        if (online && !busy && !pending.width) return true;
    }
    return online ? fail("display drain timeout") : false;
}
