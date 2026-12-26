#include "qemu.h"
#include "desktop/keyboard.h"
#include "platform.h"
#include "virtio.h"

/* QEMU's tablet and keyboard, virtio's input devices (section 5.8), each with
 * a queue of events as Linux's evdev has them. */
enum {
    EVENTS = VIRTIO_QUEUE_MAX,
    EV_BITS = 0x11, /* what a device can tell about itself */
    ABS_INFO = 0x12,
    EV_SYN = 0,
    EV_KEY = 1,
    EV_REL = 2,
    EV_ABS = 3,
    SYN_REPORT = 0,
    SYN_DROPPED = 3,
    ABS_X = 0,
    ABS_Y = 1,
    REL_HWHEEL = 6,
    REL_WHEEL = 8,
    BTN_LEFT = 0x110
};

struct input_event {
    uint16_t type, code;
    uint32_t value;
};

static struct source {
    struct virtio_queue queue;
    volatile struct input_event events[EVENTS] __attribute__((aligned(16)));
    uintptr_t device;
} tablet, keyboard;

static struct {
    int32_t minimum, maximum;
    uint32_t extent; /* the screen's, in pixels */
} axes[2];

/* The first size bytes of a device's answer to a question. */
static bool describe(uintptr_t device, uint8_t select, uint8_t subsel, void *out, unsigned size) {
    mmio_write8(device + VIRTIO_CONFIG, select);
    mmio_write8(device + VIRTIO_CONFIG + 1, subsel);
    barrier();
    uint8_t answered;
    return virtio_config(device, 2, &answered, 1) && answered >= size && answered <= 128 &&
           virtio_config(device, 8, out, size);
}

static bool is_tablet(uintptr_t device) {
    for (unsigned axis = ABS_X; axis <= ABS_Y; ++axis) {
        int32_t info[5]; /* minimum, maximum, fuzz, flat, resolution */
        if (!describe(device, ABS_INFO, axis, info, sizeof(info)) || info[0] >= info[1])
            return false;
        axes[axis].minimum = info[0];
        axes[axis].maximum = info[1];
    }
    return true;
}

/* Enter and A, not just a pointer's buttons. */
static bool is_keyboard(uintptr_t device) {
    uint32_t bits;
    return describe(device, EV_BITS, EV_KEY, &bits, sizeof(bits)) && (bits >> 24 & 0x50) == 0x50;
}

static void offer(struct source *s, unsigned id) {
    virtio_offer(&s->queue, id,
                 &(struct virtio_part){&s->events[id], sizeof(s->events[id]), true}, 1);
}

static bool open(struct source *s, const struct platform_devices *devices,
                 bool (*fits)(uintptr_t)) {
    for (unsigned i = 0; (s->device = virtio_find(devices, VIRTIO_INPUT, i)); ++i) {
        if (s == &keyboard && s->device == tablet.device) continue;
        if (virtio_start(s->device, 0, 0) && fits(s->device) &&
            virtio_queue_init(&s->queue, s->device, 0, EVENTS) && virtio_run(s->device)) {
            for (unsigned id = 0; id < EVENTS; ++id) offer(s, id);
            virtio_kick(&s->queue);
            return true;
        }
        virtio_stop(&s->device);
    }
    return false;
}

bool qemu_input_init(const struct platform_devices *devices, uint32_t width, uint32_t height) {
    axes[ABS_X].extent = width;
    axes[ABS_Y].extent = height;
    if (!open(&tablet, devices, is_tablet)) return false;
    (void)open(&keyboard, devices, is_keyboard);
    return true;
}

/* The next event: 1, 0 without one, or -1 once, when the device is stopped. */
static int receive(struct source *s, struct input_event *event) {
    if (!s->device) return 0;
    uint32_t bytes;
    int id = virtio_take(&s->queue, &bytes);
    if (id >= 0 && bytes == sizeof(*event)) {
        event->type = s->events[id].type;
        event->code = s->events[id].code;
        event->value = s->events[id].value;
        offer(s, (unsigned)id);
        virtio_kick(&s->queue);
        return 1;
    }
    if (id == VIRTIO_NONE && !(mmio_read32(s->device + VIRTIO_INTERRUPT) & 2)) return 0;
    virtio_stop(&s->device);
    return -1;
}

static uint32_t position(unsigned axis, int32_t value) {
    int64_t offset = (int64_t)value - axes[axis].minimum,
            span = (int64_t)axes[axis].maximum - axes[axis].minimum;
    if (offset < 0) offset = 0;
    if (offset > span) offset = span;
    return (uint32_t)((uint64_t)offset * (axes[axis].extent - 1) / (uint64_t)span);
}

static int32_t add_wheel(int32_t total, int32_t value) {
    if (value > 127) value = 127;
    if (value < -127) value = -127;
    total += value;
    return total > 127 ? 127 : total < -127 ? -127 : total;
}

bool qemu_pointer_poll(struct pointer_event *event, int32_t *dx, int32_t *dy) {
    static struct pointer_event pointer;
    static int32_t wheel_x, wheel_y;
    struct input_event e;
    for (unsigned budget = 0; budget < EVENTS; ++budget) {
        int got = receive(&tablet, &e);
        if (!got) return false;
        bool lost = got < 0 || (e.type == EV_SYN && e.code == SYN_DROPPED);
        if (lost) {
            pointer.down = false;
            wheel_x = wheel_y = 0;
        }
        if (lost || (e.type == EV_SYN && e.code == SYN_REPORT)) {
            *event = pointer;
            event->cancelled = lost;
            *dx = wheel_x;
            *dy = wheel_y;
            wheel_x = wheel_y = 0;
            return true;
        }
        int32_t value = (int32_t)e.value;
        if (e.type == EV_ABS && e.code == ABS_X) pointer.x = position(ABS_X, value);
        else if (e.type == EV_ABS && e.code == ABS_Y) pointer.y = position(ABS_Y, value);
        else if (e.type == EV_KEY && e.code == BTN_LEFT && e.value <= 1) pointer.down = value;
        else if (e.type == EV_REL && e.code == REL_WHEEL) wheel_y = add_wheel(wheel_y, value);
        else if (e.type == EV_REL && e.code == REL_HWHEEL) wheel_x = add_wheel(wheel_x, value);
    }
    return false;
}

void qemu_keyboard_poll(void) {
    struct input_event e;
    int got = 0;
    for (unsigned budget = 0; budget < EVENTS && (got = receive(&keyboard, &e)) > 0; ++budget)
        if (e.type == EV_KEY && e.code < 256 && e.value <= 1)
            keyboard_key((uint8_t)e.code, e.value);
        else if (e.type == EV_SYN && e.code == SYN_DROPPED) keyboard_reset();
    if (got < 0) keyboard_reset();
}
