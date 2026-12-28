#include "host.h"
#include "desktop/keyboard.h"
#include "platform.h"

/* USB keyboards and pointers, on any controller (kernel/usb/host.h): a PC's
 * xHCI, the phones' EHCI, the tablet's MUSB. A keyboard reports in the boot
 * protocol: eight bytes, the modifiers and up to six keys held, turned into
 * Linux key codes (the HID usage tables' keyboard page) for the desktop's
 * keyboard (kernel/desktop/keyboard.c). Other HID interfaces report as their
 * report descriptors say, which a small parser reads: a pointer (a mouse, or
 * QEMU's tablet) for its first button, X, Y and wheel, relative motion moving
 * a position kept on the desktop's part of the screen and absolute positions
 * spanning the screen and stopping at the desktop's edges; and a keyboard's
 * consumer controls (its own interface, or a wireless receiver's beside its
 * mouse) for Volume Up and Down, the Consumer page's 0xe9 and 0xea, as bits
 * or among an array's usages, which type as Linux's 115 and 114. Joystick and
 * Game Pad application collections are ignored so controller sticks do not
 * hijack the pointer.
 * https://www.usb.org/hid (Device Class Definition for HID 1.11: 6.2.2 and
 * appendix B; HID Usage Tables 1.4: 4, 9 and 10, the generic desktop,
 * button and keyboard pages). */
#define KEYBOARDS 4
#define POINTERS  6
#define SAMPLES   64
#define REPORT    64

struct keyboard {
    const struct usb_host *host;
    struct usb_endpoint in;
    uint8_t report[8] __attribute__((aligned(8)));
    uint8_t last[8];
    bool used;
};

struct field {
    uint16_t offset;
    uint8_t size;
    bool present, relative;
    int32_t minimum, maximum;
};

/* A Consumer-page array: count usages of size bits from offset, each an
 * index from minimum into a usage range (from first) or a list. */
struct usage_array {
    uint16_t offset, first, last, usages[16];
    uint8_t size, count, listed;
    bool present, range;
    int32_t minimum, maximum;
};

struct pointer {
    const struct usb_host *host;
    struct usb_endpoint in;
    uint8_t report[REPORT] __attribute__((aligned(REPORT)));
    struct field button, x, y, wheel;
    struct field volume[2]; /* up, down: bits */
    struct usage_array consumer;
    uint8_t id, volume_id; /* the pointer's report and the volume keys' */
    bool ids, used, pointing, button_held, volume_held[2];
};

static struct keyboard keyboards[KEYBOARDS];
static struct pointer pointers[POINTERS];
static uint8_t report_descriptor[512] __attribute__((aligned(512)));

static struct usb_pointer samples[SAMPLES];
static unsigned sample_head, sample_tail;
static int32_t pointer_x, pointer_y;
static bool ps2_down;
static uint32_t screen_width = 1, screen_height = 1, area_left, area_top, area_width = 1,
                area_height = 1;

/* The keyboard page's usages 0x04 to 0x65, and Volume Up and Down (0x80,
 * 0x81), as Linux key codes; 0 has none. */
static const uint8_t usage_codes[0x82] = {
    [0x04] = 30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38, 50,
    [0x11] = 49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44,
    [0x1e] = 2, 3, 4, 5, 6, 7, 8, 9, 10, 11,
    [0x28] = 28, 1, 14, 15, 57, 12, 13, 26, 27, 43, 43, 39, 40, 41, 51, 52, 53, 58,
    [0x3a] = 59, 60, 61, 62, 63, 64, 65, 66, 67, 68, 87, 88,
    [0x46] = 99, 70, 119, 110, 102, 104, 111, 107, 109, 106, 105, 108, 103,
    [0x53] = 69, 98, 55, 74, 78, 96, 79, 80, 81, 75, 76, 77, 71, 72, 73, 82, 83, 86, 127,
    [0x80] = 115, 114};
/* The modifier bits, left control first. */
static const uint8_t modifier_codes[8] = {29, 42, 56, 125, 97, 54, 100, 126};
/* The Consumer page's Volume Up and Down. */
static const uint8_t volume_codes[2] = {115, 114};

static bool holds(const uint8_t *report, uint8_t usage) {
    for (unsigned i = 2; i < 8; ++i)
        if (report[i] == usage) return true;
    return false;
}

static void keyboard_report(struct keyboard *k, const uint8_t *report, uint32_t length) {
    if (length < 8 || report[2] == 1) return; /* short, or too many keys held */
    for (unsigned bit = 0; bit < 8; ++bit)
        if ((report[0] ^ k->last[0]) & (1u << bit))
            keyboard_key(modifier_codes[bit], report[0] & (1u << bit));
    for (unsigned i = 2; i < 8; ++i) {
        uint8_t before = k->last[i], now = report[i];
        if (before >= 4 && before < sizeof(usage_codes) && !holds(report, before))
            keyboard_key(usage_codes[before], false);
        if (now >= 4 && now < sizeof(usage_codes) && !holds(k->last, now))
            keyboard_key(usage_codes[now], true);
    }
    memcpy(k->last, report, 8);
}

static uint32_t bits(const uint8_t *data, uint32_t length, unsigned offset, unsigned size) {
    uint32_t value = 0;
    for (unsigned i = 0; i < size && i < 32; ++i) {
        unsigned bit = offset + i;
        if (bit / 8 < length && (data[bit / 8] >> (bit % 8) & 1)) value |= 1u << i;
    }
    return value;
}

static int32_t field_value(const struct field *f, const uint8_t *data, uint32_t length) {
    uint32_t value = bits(data, length, f->offset, f->size);
    if ((f->minimum < 0 || f->relative) && f->size && f->size < 32 && value >> (f->size - 1))
        return (int32_t)(value | ~0u << f->size);
    return (int32_t)value;
}

static int32_t clamp(int64_t value, uint32_t start, uint32_t extent) {
    return value < start                      ? (int32_t)start
           : value >= (int64_t)start + extent ? (int32_t)(start + extent - 1)
                                              : (int32_t)value;
}

/* The shared pointer stays down until the last device holding it lets go. */
static bool pointer_down(void) {
    for (unsigned i = 0; i < POINTERS; ++i)
        if (pointers[i].used && pointers[i].button_held) return true;
    return ps2_down;
}

static void push_sample(int32_t wheel) {
    struct usb_pointer sample = {pointer_x, pointer_y, wheel, pointer_down()};
    unsigned next = (sample_tail + 1) % SAMPLES;
    if (next == sample_head) {
        /* Coalesce motion, but make room for a button transition: a final
         * release may be the last report the device sends. */
        struct usb_pointer *last = &samples[(sample_tail + SAMPLES - 1) % SAMPLES];
        if (last->down == sample.down) {
            int64_t wheel_sum = (int64_t)sample.wheel + last->wheel;
            sample.wheel = wheel_sum > INT32_MAX ? INT32_MAX :
                           wheel_sum < INT32_MIN ? INT32_MIN : (int32_t)wheel_sum;
            *last = sample;
            return;
        }
        sample_head = (sample_head + 1) % SAMPLES;
    }
    samples[sample_tail] = sample;
    sample_tail = next;
}

static void motion(int32_t dx, int32_t dy, int32_t wheel) {
    pointer_x = clamp((int64_t)pointer_x + dx, area_left, area_width);
    pointer_y = clamp((int64_t)pointer_y + dy, area_top, area_height);
    push_sample(wheel);
}

static bool has_volume(const struct pointer *p) {
    return p->volume[0].present || p->volume[1].present || p->consumer.present;
}

/* Volume Up and Down held or not, as key transitions. */
static void volume_report(struct pointer *p, const uint8_t *report, uint32_t length) {
    bool held[2] = {false, false};
    for (unsigned k = 0; k < 2; ++k)
        if (p->volume[k].present) held[k] = bits(report, length, p->volume[k].offset, 1);
    const struct usage_array *a = &p->consumer;
    for (unsigned i = 0; a->present && i < a->count; ++i) {
        int32_t value = (int32_t)bits(report, length, (unsigned)a->offset + i * a->size, a->size);
        if (value < a->minimum || value > a->maximum) continue;
        uint32_t index = (uint32_t)(value - a->minimum);
        uint32_t usage = a->range ? (index <= (uint32_t)(a->last - a->first) ? a->first + index : 0)
                                  : index < a->listed ? a->usages[index] : 0;
        if (usage == 0xe9) held[0] = true;
        else if (usage == 0xea) held[1] = true;
    }
    for (unsigned k = 0; k < 2; ++k)
        if (held[k] != p->volume_held[k]) {
            p->volume_held[k] = held[k];
            keyboard_key(volume_codes[k], held[k]);
        }
}

static void pointer_report(struct pointer *p, const uint8_t *report, uint32_t length) {
    unsigned id = 0;
    if (p->ids) {
        if (!length) return;
        id = report[0];
        ++report;
        --length;
    }
    if (has_volume(p) && id == p->volume_id) volume_report(p, report, length);
    if (!p->pointing || id != p->id) return;
    p->button_held = p->button.present && bits(report, length, p->button.offset, 1);
    int32_t wheel = p->wheel.present ? field_value(&p->wheel, report, length) : 0;
    if (p->x.relative) {
        motion(field_value(&p->x, report, length), field_value(&p->y, report, length), wheel);
        return;
    }
    int64_t span_x = (int64_t)p->x.maximum - p->x.minimum + 1,
            span_y = (int64_t)p->y.maximum - p->y.minimum + 1;
    if (span_x > 0)
        pointer_x = clamp(((int64_t)field_value(&p->x, report, length) - p->x.minimum) *
                              screen_width / span_x,
                          area_left, area_width);
    if (span_y > 0)
        pointer_y = clamp(((int64_t)field_value(&p->y, report, length) - p->y.minimum) *
                              screen_height / span_y,
                          area_top, area_height);
    push_sample(wheel);
}

/* Whether a keyboard or pointer is an endpoint's, any of a device's (DCI zero)
 * or of any device (no host). */
static bool matches(const struct usb_host *its_host, const struct usb_endpoint *in,
                    const struct usb_host *host, unsigned slot, uint8_t dci) {
    return !host || (its_host == host && in->slot == slot && (!dci || in->dci == dci));
}

static bool keyboard_of(const struct keyboard *k, const struct usb_host *host, unsigned slot,
                        uint8_t dci) {
    return k->used && matches(k->host, &k->in, host, slot, dci);
}

static bool pointer_of(const struct pointer *p, const struct usb_host *host, unsigned slot,
                       uint8_t dci) {
    return p->used && matches(p->host, &p->in, host, slot, dci);
}

void usb_hid_report(const struct usb_host *host, unsigned slot, uint8_t dci, const uint8_t *data,
                    uint32_t length) {
    for (unsigned i = 0; i < KEYBOARDS; ++i)
        if (keyboard_of(&keyboards[i], host, slot, dci))
            keyboard_report(&keyboards[i], data, length);
    for (unsigned i = 0; i < POINTERS; ++i)
        if (pointer_of(&pointers[i], host, slot, dci)) pointer_report(&pointers[i], data, length);
}

/* An Input item's array of Consumer-page usages, the first one found, in
 * the report the volume keys use. */
static void consumer_array(struct pointer *p, unsigned id, unsigned offset, uint32_t size,
                           uint32_t count, int32_t minimum, int32_t maximum, bool range,
                           uint32_t usage_minimum, uint32_t usage_maximum, const uint32_t *usages,
                           unsigned usage_count) {
    if (size > 16 || !count || count > 255 || minimum < 0 || maximum < minimum ||
        offset > UINT16_MAX || p->consumer.present || (has_volume(p) && p->volume_id != id))
        return;
    /* An interface can put other consumer selectors on earlier reports.
     * Reserve this array only for a selector the volume keys actually use. */
    uint32_t last = (uint32_t)(maximum - minimum);
    bool volume = false;
    if (range) {
        if ((usage_minimum >> 16) != 0x0c || (usage_maximum >> 16) != 0x0c) return;
        for (uint32_t usage = 0x000c00e9; usage <= 0x000c00ea; ++usage)
            if (usage >= usage_minimum && usage <= usage_maximum && usage - usage_minimum <= last)
                volume = true;
    } else {
        for (unsigned i = 0; i < usage_count && i <= last; ++i)
            if (usages[i] == 0x000c00e9 || usages[i] == 0x000c00ea) volume = true;
    }
    if (!volume) return;
    struct usage_array *a = &p->consumer;
    *a = (struct usage_array){.offset = (uint16_t)offset,
                              .first = (uint16_t)usage_minimum,
                              .last = (uint16_t)usage_maximum,
                              .size = (uint8_t)size,
                              .count = (uint8_t)count,
                              .present = true,
                              .range = range,
                              .minimum = minimum,
                              .maximum = maximum};
    for (unsigned i = 0; !range && i < usage_count && i < 16; ++i)
        a->usages[a->listed++] = usages[i] >> 16 == 0x0c ? (uint16_t)usages[i] : 0;
    p->volume_id = (uint8_t)id;
}

/* First find a report with a matching pair of axes. Then read the fields
 * in that report, including buttons or wheels described before either axis.
 * Other reports may have unrelated fields at the same offsets. Ignore
 * Joystick/Game Pad collections so controller sticks are not treated as mice. */
static bool parse_report_fields(const uint8_t *d, unsigned n, struct pointer *p, uint8_t *axes) {
    struct globals {
        uint32_t page, size, count, id, maximum_raw;
        int32_t minimum, maximum_signed;
    } global = {0}, stack[8];
    unsigned depth = 0;
    unsigned collections = 0, ignored = 0;
    uint32_t usages[16], usage_minimum = 0, usage_maximum = 0;
    unsigned usage_count = 0;
    bool range = false;
    static uint16_t offsets[256];
    memset(offsets, 0, sizeof(offsets));
    for (unsigned at = 0; at < n;) {
        uint8_t prefix = d[at++];
        if (prefix == 0xfe) { /* a long item */
            if (at >= n) break;
            at += 2u + d[at];
            continue;
        }
        unsigned length = prefix & 3 ? 1u << ((prefix & 3) - 1) : 0, type = (prefix >> 2) & 3,
                 tag = prefix >> 4;
        if (at + length > n) break;
        uint32_t value = 0;
        for (unsigned i = 0; i < length; ++i) value |= (uint32_t)d[at + i] << (8 * i);
        int32_t signed_value = length && length < 4 && value >> (8 * length - 1)
                                   ? (int32_t)(value | ~0u << (8 * length))
                                   : (int32_t)value;
        at += length;
        if (type == 1) {
            if (tag == 0) global.page = value;
            else if (tag == 1) global.minimum = signed_value;
            else if (tag == 2) {
                global.maximum_raw = value;
                global.maximum_signed = signed_value;
            } else if (tag == 7) global.size = value;
            else if (tag == 8 && value < 256) {
                global.id = value;
                p->ids = true;
            } else if (tag == 9) global.count = value;
            else if (tag == 10) { /* PUSH */
                if (depth == sizeof(stack) / sizeof(*stack)) return false;
                stack[depth++] = global;
            } else if (tag == 11) { /* POP */
                if (!depth) return false;
                global = stack[--depth];
            }
        } else if (type == 2) {
            uint32_t usage = length == 4 ? value : global.page << 16 | value;
            if (tag == 0 && usage_count < 16) usages[usage_count++] = usage;
            else if (tag == 1) {
                usage_minimum = usage;
                range = true;
            } else if (tag == 2) usage_maximum = usage;
        } else if (type == 0) {
            if (tag == 10) { /* Collection */
                ++collections;
                if (!ignored && value == 1 && usage_count &&
                    (usages[0] == 0x00010004 || usages[0] == 0x00010005))
                    ignored = collections;
            } else if (tag == 12 && collections) { /* End Collection */
                if (ignored == collections) ignored = 0;
                --collections;
            }
            if (tag == 8 && global.size) {
                unsigned start = offsets[global.id], room = (REPORT * 8 - start) / global.size;
                unsigned fields = global.count < room ? global.count : room;
                /* Every Input item occupies bits, including padding and
                 * fields too wide to decode. Only inspect fields that fit
                 * in the interrupt buffer. */
                offsets[global.id] =
                    global.count > room ? REPORT * 8 : start + fields * global.size;
                bool constant = value & 1, variable = value & 2, relative = value & 4;
                int32_t maximum =
                    global.minimum >= 0 ? (int32_t)global.maximum_raw : global.maximum_signed;
                if (!ignored && !axes && !constant && !variable)
                    consumer_array(p, global.id, start, global.size, fields, global.minimum,
                                   maximum, range, usage_minimum, usage_maximum, usages,
                                   usage_count);
                bool wanted = !ignored && !constant && variable && global.size <= 32;
                for (unsigned f = 0; wanted && f < fields; ++f) {
                    uint32_t usage = 0;
                    if (range) {
                        usage = usage_maximum;
                        if (usage_minimum <= usage_maximum && f <= usage_maximum - usage_minimum)
                            usage = usage_minimum + f;
                    } else if (usage_count) usage = usages[f < usage_count ? f : usage_count - 1];
                    struct field field = {(uint16_t)(start + f * global.size),
                                          (uint8_t)global.size,
                                          true,
                                          relative,
                                          global.minimum,
                                          maximum};
                    if (axes) {
                        unsigned axis = usage == 0x00010030 ? 1 : usage == 0x00010031 ? 2 : 0;
                        unsigned shift = relative ? 2 : 0;
                        axes[global.id] |= axis << shift;
                        if (((axes[global.id] >> shift) & 3) == 3) {
                            p->id = (uint8_t)global.id;
                            p->pointing = true;
                            p->x.relative = relative;
                            return true;
                        }
                        continue;
                    }
                    struct field *target = 0;
                    if (usage == 0x000c00e9 || usage == 0x000c00ea) {
                        struct field *v = &p->volume[usage == 0x000c00ea];
                        if (!v->present && (!has_volume(p) || p->volume_id == global.id)) {
                            *v = field;
                            p->volume_id = (uint8_t)global.id;
                        }
                        continue;
                    }
                    if (!p->pointing || p->id != global.id) continue;
                    if (usage == 0x00090001) target = &p->button;
                    else if (usage == 0x00010030 && relative == p->x.relative) target = &p->x;
                    else if (usage == 0x00010031 && relative == p->x.relative) target = &p->y;
                    else if (usage == 0x00010038) target = &p->wheel;
                    if (target && !target->present) *target = field;
                }
            }
            usage_count = 0;
            range = false;
        }
    }
    return true;
}

static bool parse_report(const uint8_t *d, unsigned n, struct pointer *p) {
    uint8_t axes[256] = {0};
    return parse_report_fields(d, n, p, axes) && parse_report_fields(d, n, p, 0) &&
           (p->pointing || has_volume(p));
}

unsigned usb_hid_kinds(const struct usb_host *host, unsigned slot, uint8_t dci) {
    unsigned kinds = 0;
    for (unsigned i = 0; i < KEYBOARDS; ++i)
        if (keyboard_of(&keyboards[i], host, slot, dci)) kinds |= USB_HID_KEYBOARD;
    for (unsigned i = 0; i < POINTERS; ++i)
        if (pointer_of(&pointers[i], host, slot, dci))
            kinds |= (pointers[i].pointing ? USB_HID_POINTER : 0) |
                     (has_volume(&pointers[i]) ? USB_HID_VOLUME : 0);
    return kinds;
}

unsigned usb_hid_attached(void) { return usb_hid_kinds(0, 0, 0); }

/* A report's transfer: the endpoint's packet, at most a report buffer. */
static uint32_t transfer_length(const struct usb_endpoint *in) {
    return in->max_packet && in->max_packet < REPORT ? in->max_packet : REPORT;
}

bool usb_hid_attach(const struct usb_host *host, unsigned slot, unsigned interface,
                    uint8_t protocol, const struct usb_endpoint *in, uint16_t report_length) {
    /* No repeats while nothing changes (SET_IDLE 0), which some refuse. */
    (void)host->control(slot, 0x21, 0x0a, 0, (uint16_t)interface, 0, 0, 200000);
    if (protocol == 1) {
        for (unsigned i = 0; i < KEYBOARDS; ++i) {
            struct keyboard *k = &keyboards[i];
            if (k->used) continue;
            if (!host->control(slot, 0x21, 0x0b, 0, (uint16_t)interface, 0, 0, 200000))
                return false;
            *k = (struct keyboard){.host = host, .in = *in, .used = true};
            return host->interrupt_in(&k->in, k->report, sizeof(k->report)) || (k->used = false);
        }
        return false;
    }
    if (!report_length || report_length > sizeof(report_descriptor) ||
        !host->control(slot, 0x81, 6, 0x2200, (uint16_t)interface, report_descriptor, report_length,
                       200000))
        return false;
    struct pointer *p = 0;
    for (unsigned i = 0; i < POINTERS && !p; ++i)
        if (!pointers[i].used) p = &pointers[i];
    if (!p) return false;
    *p = (struct pointer){.host = host, .in = *in};
    p->used = parse_report(report_descriptor, report_length, p);
    if (!p->used) return false;
    /* The report protocol, which the descriptor describes. */
    (void)host->control(slot, 0x21, 0x0b, 1, (uint16_t)interface, 0, 0, 200000);
    return host->interrupt_in(&p->in, p->report, transfer_length(in)) || (p->used = false);
}

void usb_hid_detach(const struct usb_host *host, unsigned slot) {
    usb_hid_detach_endpoint(host, slot, 0);
}

void usb_hid_detach_endpoint(const struct usb_host *host, unsigned slot, uint8_t dci) {
    for (unsigned i = 0; i < KEYBOARDS; ++i)
        if (keyboard_of(&keyboards[i], host, slot, dci)) {
            keyboards[i].used = false;
            keyboard_reset();
        }
    for (unsigned i = 0; i < POINTERS; ++i)
        if (pointer_of(&pointers[i], host, slot, dci)) {
            pointers[i].used = false;
            for (unsigned k = 0; k < 2; ++k)
                if (pointers[i].volume_held[k]) keyboard_key(volume_codes[k], false);
            if (pointers[i].button_held && !pointer_down()) push_sample(0);
        }
}

void usb_hid_motion(int32_t dx, int32_t dy, int32_t wheel, bool down) {
    ps2_down = down;
    motion(dx, dy, wheel);
}

void usb_input_screen(uint32_t screen_w, uint32_t screen_h, uint32_t left, uint32_t top,
                      uint32_t width, uint32_t height) {
    screen_width = screen_w ? screen_w : 1;
    screen_height = screen_h ? screen_h : 1;
    area_left = left;
    area_top = top;
    area_width = width ? width : 1;
    area_height = height ? height : 1;
    pointer_x = (int32_t)(area_left + area_width / 2);
    pointer_y = (int32_t)(area_top + area_height / 2);
}

bool usb_pointer_poll(struct usb_pointer *pointer) {
    if (sample_head == sample_tail) return false;
    *pointer = samples[sample_head];
    sample_head = (sample_head + 1) % SAMPLES;
    return true;
}
