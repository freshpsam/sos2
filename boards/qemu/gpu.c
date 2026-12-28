#include "qemu.h"
#include "platform.h"
#include "user_abi.h"
#include "boot/layout.h"
#include "desktop/display.h"
#include "desktop/graphics.h"
#include "virtio.h"

/* QEMU's display, virtio's GPU (section 5.7) as a scanout for what the CPU
 * drew: its 2D commands alone, one at a time and none fenced, as QEMU
 * processes each before answering it. Rendering writes the shadow surface;
 * the device reads a separate snapshot, refreshed only once the previous
 * frame's flush completed. */
enum {
    TIMEOUT_US = 1000000,
    EVENTS = VIRTIO_CONFIG, /* its registers: a window's changes, then their clearing */
    EVENTS_CLEAR = VIRTIO_CONFIG + 4,
    GET_DISPLAY_INFO = 0x100,
    CREATE_2D = 0x101,
    SET_SCANOUT = 0x103,
    FLUSH = 0x104,
    TRANSFER = 0x105,
    ATTACH = 0x106,
    OK_NODATA = 0x1100,
    OK_DISPLAY_INFO = 0x1101
};

struct header {
    uint32_t type, flags;
    uint64_t fence;
    uint32_t context;
    uint8_t ring, pad[3];
};

static union {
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
        struct user_surface_rect rect;
        uint32_t scanout, id;
    } scanout;

    struct {
        struct header h;
        struct user_surface_rect rect;
        uint64_t offset;
        uint32_t id, pad;
    } transfer;

    struct {
        struct header h;
        struct user_surface_rect rect;
        uint32_t id, pad;
    } flush;
} request __attribute__((aligned(16)));

static volatile struct {
    struct header h;

    struct {
        struct user_surface_rect rect;
        uint32_t enabled, flags;
    } modes[16]; /* GET_DISPLAY_INFO's */
} reply __attribute__((aligned(16)));

_Static_assert(sizeof(struct header) == 24, "GPU control header ABI");
_Static_assert(sizeof(reply) == 408, "GPU display-info ABI");
_Static_assert(sizeof(request.transfer) == 56, "GPU transfer ABI");
/* The scanout is the display's window's own pixels, as many as the desktop
 * composes (SOS2_DESKTOP_PIXELS) where the scaler draws them
 * (gfx_scanout_fits), which the desktop draws at as on the phones
 * (kernel/desktop/page_host.c). At sos2.scale=1, or in a larger window,
 * it is the desktop itself: as wide as the window is shaped
 * (display_screen_width), and SCREEN_HEIGHT tall. */
static uint32_t screen_width, screen_height;
static uint32_t shadow[SOS2_DESKTOP_PIXELS] __attribute__((aligned(4096)));
static uint32_t backing[SOS2_DESKTOP_PIXELS] __attribute__((aligned(4096)));
static struct virtio_queue queue;
static uintptr_t device; /* 0 from a failure on, until reboot */
static unsigned scanout;

static enum { IDLE, UPLOADING, FLUSHING, DISPLAY_INFO } phase; /* the command under way */
static struct user_surface_rect pending, frame;

static bool fail(void) {
    virtio_stop(&device);
    phase = IDLE;
    return false;
}

static void submit(unsigned type, unsigned bytes) {
    request.header = (struct header){.type = type};
    memset((void *)&reply, 0, sizeof(reply));
    virtio_ask(&queue, (struct virtio_part[]){
        {&request, bytes, false},
        {&reply, type == GET_DISPLAY_INFO ? sizeof(reply) : sizeof(reply.h), true}}, 2);
}

/* 0: pending, 1: done as asked, -1: failure. Never spin at runtime. */
static int complete(void) {
    bool info = request.header.type == GET_DISPLAY_INFO;
    int result = virtio_answered(&queue, info ? sizeof(reply) : sizeof(reply.h), TIMEOUT_US);
    if (!result) return 0;
    if (result > 0 && reply.h.type == (info ? OK_DISPLAY_INFO : OK_NODATA) && !reply.h.flags &&
        !reply.h.fence && !reply.h.context && !reply.h.ring)
        return 1;
    fail();
    return -1;
}

/* At start-up only: waits for the answer. */
static bool finished(void) {
    int result;
    while (!(result = complete())) { }
    return result > 0;
}

/* Sends frame's pixels in backing to the host. */
static void transfer(void) {
    request.transfer.rect = frame;
    request.transfer.offset = ((uint64_t)frame.y * screen_width + frame.x) * 4;
    request.transfer.id = 1;
    request.transfer.pad = 0;
    submit(TRANSFER, sizeof(request.transfer));
    phase = UPLOADING;
}

/* Shows frame of what the host holds. */
static void flush(void) {
    request.flush.rect = frame;
    request.flush.id = 1;
    request.flush.pad = 0;
    submit(FLUSH, sizeof(request.flush));
    phase = FLUSHING;
}

bool qemu_display_init(const struct platform_devices *devices, struct framebuffer *out) {
    if (virtio_find(devices, VIRTIO_GPU, 1) || !(device = virtio_find(devices, VIRTIO_GPU, 0)))
        return false;
    uint32_t scanouts;
    if (!virtio_start(device, 0, 0) || !virtio_queue_init(&queue, device, 0, 8) ||
        !virtio_config(device, 8, &scanouts, sizeof(scanouts)) || !virtio_run(device))
        return fail();
    submit(GET_DISPLAY_INFO, sizeof(request.header));
    if (!finished()) return false;
    while (scanout < scanouts && scanout < 16 && !reply.modes[scanout].enabled) ++scanout;
    if (scanout == scanouts || scanout == 16) return fail();
    uint32_t window_width = reply.modes[scanout].rect.width,
             window_height = reply.modes[scanout].rect.height;
    if (display_scale(devices->bootargs) > 1000 && window_height >= SCREEN_HEIGHT &&
        window_width >= USER_SURFACE_WIDTH_MIN && gfx_scanout_fits(window_width, window_height) &&
        (uint64_t)window_width * window_height <= SOS2_DESKTOP_PIXELS) {
        screen_width = window_width;
        screen_height = window_height;
    } else {
        screen_width = display_screen_width(window_width, window_height);
        screen_height = SCREEN_HEIGHT;
    }
    pending = frame = (struct user_surface_rect){0, 0, screen_width, screen_height};
    request.create.id = 1;
    request.create.format = 2; /* B8G8R8X8_UNORM */
    request.create.width = screen_width;
    request.create.height = screen_height;
    submit(CREATE_2D, sizeof(request.create));
    if (!finished()) return false;
    request.attach.id = 1;
    request.attach.entries = 1;
    request.attach.address = (uintptr_t)backing;
    request.attach.bytes = screen_width * screen_height * 4;
    request.attach.pad = 0;
    submit(ATTACH, sizeof(request.attach));
    if (!finished()) return false;
    transfer();
    if (!finished()) return false;
    request.scanout.rect = frame;
    request.scanout.scanout = scanout;
    request.scanout.id = 1;
    submit(SET_SCANOUT, sizeof(request.scanout));
    if (!finished()) return false;
    flush();
    if (!finished()) return false;
    phase = IDLE;
    *out = (struct framebuffer){.pixels = shadow,
                                .width = screen_width,
                                .height = screen_height,
                                .stride = screen_width * 4,
                                .format = PIXEL_XRGB8888};
    return true;
}

void qemu_display_damage(unsigned x, unsigned y, unsigned width, unsigned height) {
    if (!device || !width || !height || x >= screen_width || y >= screen_height) return;
    if (width > screen_width - x) width = screen_width - x;
    if (height > screen_height - y) height = screen_height - y;
    pixel_rect_join(&pending, (struct user_surface_rect){x, y, width, height});
}

void qemu_display_poll(void) {
    if (!device) return;
    if (phase != IDLE) {
        if (complete() <= 0) return;
        if (phase == UPLOADING) {
            flush();
            return;
        }
        if (phase == DISPLAY_INFO) {
            if (!reply.modes[scanout].enabled) {
                fail(); /* the display is gone */
                return;
            }
            pending = (struct user_surface_rect){0, 0, screen_width, screen_height};
        }
        phase = IDLE;
    }
    if (mmio_read32(device + EVENTS) & 1) {
        mmio_write32(device + EVENTS_CLEAR, 1);
        submit(GET_DISPLAY_INFO, sizeof(request.header));
        phase = DISPLAY_INFO;
        return;
    }
    if (!pending.width) return;
    frame = pending;
    pending = (struct user_surface_rect){0};
    /* New paints accumulate in shadow and pending while the host owns backing. */
    for (unsigned y = frame.y; y < frame.y + frame.height; ++y)
        memcpy(backing + y * screen_width + frame.x, shadow + y * screen_width + frame.x,
               frame.width * 4);
    transfer();
}

void qemu_display_sync(void) {
    for (uint64_t start = time_us(); device && (phase != IDLE || pending.width);) {
        if (time_us() - start >= TIMEOUT_US) fail();
        qemu_display_poll();
    }
}
