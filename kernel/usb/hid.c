#include "usb_host.h"
#include "platform.h"

/* USB keyboards, pointers and gamepads, on any controller
 * (include/usb_host.h): a PC's xHCI, the phones' EHCI, the tablet's MUSB. A
 * keyboard reports in the boot protocol: eight bytes, the modifiers and up
 * to six keys held, turned into Linux key codes (the HID usage tables'
 * keyboard page) with kernel/input.c's modifiers, Caps Lock and repeat.
 * Other HID interfaces report as their report descriptors say, which a small
 * parser reads: a pointer (a mouse, or QEMU's tablet) for its first button,
 * X, Y and wheel, relative motion moving a position kept on the desktop's
 * part of the screen and absolute positions spanning the screen and
 * stopping at the desktop's edges; and a keyboard's consumer controls (its
 * own interface, or a wireless receiver's beside its mouse) for Volume Up
 * and Down, the Consumer page's 0xe9 and 0xea, as bits or among an array's
 * usages, which type as Linux's 115 and 114. A Joystick or Game Pad
 * application collection is a gamepad (SYS_GAMEPAD_READ), whose controls
 * are none of a pointer's: its axes, X to Dial, its hat switch and its
 * buttons, in the W3C standard layout for the pads known to number them as
 * DirectInput does, and as numbered for others. An Xbox 360 pad's XInput
 * interface reports in 20 fixed bytes instead, which the standard layout
 * takes too. Rumble, a 360 pad's ring of lights and the Xbox One's pads
 * (GIP) would need interrupt OUT transfers, which no controller driver
 * makes.
 * https://www.usb.org/hid (Device Class Definition for HID 1.11: 6.2.2 and
 * appendix B; HID Usage Tables 1.4: 4, 9 and 10, the generic desktop,
 * button and keyboard pages); https://w3c.github.io/gamepad/ (the standard
 * gamepad); XInput's report as Linux's xpad driver reads it */
#define KEYBOARDS 4
#define POINTERS  6
#define KEY_QUEUE 64
#define SAMPLES   64
#define REPORT    64
/* An analogue button counts as pressed past 30/255 of its travel, as an
 * XInput trigger does (XINPUT_GAMEPAD_TRIGGER_THRESHOLD). */
#define PRESSED (USER_GAMEPAD_VALUE_MAX * 30 / 255)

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

/* A gamepad: an XInput pad, or a HID one's controls in its report (id, where
 * the interface numbers its reports): its axes by usage, X (0x30) to Dial
 * (0x37), its hat switch and its buttons, 1 first. found: the descriptor
 * has controls of a pad. */
struct gamepad {
    const struct usb_host *host;
    struct usb_endpoint in;
    uint8_t report[REPORT] __attribute__((aligned(REPORT)));
    struct field axes[8], hat, buttons[USER_GAMEPAD_BUTTON_MAX];
    uint8_t id;
    bool ids, used, xinput, found;
    struct user_gamepad state;
};

static struct keyboard keyboards[KEYBOARDS];
static struct pointer pointers[POINTERS];
static struct gamepad gamepads[USER_GAMEPAD_MAX];
static uint8_t report_descriptor[512] __attribute__((aligned(512)));

static struct {
    uint8_t code;
    bool down;
} key_queue[KEY_QUEUE];

static unsigned key_head, key_tail;
static bool key_reset;
static struct usb_pointer samples[SAMPLES];
static unsigned sample_head, sample_tail;
static int32_t pointer_x, pointer_y;
static bool ps2_down;
static uint32_t screen_width = 1, screen_height = 1, area_left, area_top, area_width = 1,
                area_height = 1;

/* The keyboard page's usages 0x04 to 0x65, and Volume Up and Down (0x80,
 * 0x81), as Linux key codes; 0 has none. */
static const uint8_t usage_codes[0x82] = {
    [0x04] = 30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38, 50, 49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44,
    [0x1e] = 2, 3, 4, 5, 6, 7, 8, 9, 10, 11,
    [0x28] = 28, 1, 14, 15, 57, 12, 13, 26, 27, 43, 43, 39, 40, 41, 51, 52, 53, 58,
    [0x3a] = 59, 60, 61, 62, 63, 64, 65, 66, 67, 68, 87, 88,
    [0x46] = 99, 70, 119, 110, 102, 104, 111, 107, 109, 106, 105, 108, 103,
    [0x53] = 69, 98, 55, 74, 78, 96, 79, 80, 81, 75, 76, 77, 71, 72, 73, 82, 83, 86, 127,
    [0x80] = 115, 114};
/* The modifier bits, left control first. */
static const uint8_t modifier_codes[8] = {29, 42, 56, 125, 97, 54, 100, 126};

static void queue_key(uint8_t code, bool down) {
    if (!code) return;
    if ((key_tail + 1) % KEY_QUEUE == key_head) {
        key_reset = true; /* lost: every key released */
        return;
    }
    key_queue[key_tail].code = code;
    key_queue[key_tail].down = down;
    key_tail = (key_tail + 1) % KEY_QUEUE;
}

static bool holds(const uint8_t *report, uint8_t usage) {
    for (unsigned i = 2; i < 8; ++i)
        if (report[i] == usage) return true;
    return false;
}

static void keyboard_report(struct keyboard *k, const uint8_t *report, uint32_t length) {
    if (length < 8 || report[2] == 1) return; /* short, or too many keys held */
    for (unsigned bit = 0; bit < 8; ++bit)
        if ((report[0] ^ k->last[0]) & (1u << bit))
            queue_key(modifier_codes[bit], report[0] & (1u << bit));
    for (unsigned i = 2; i < 8; ++i) {
        uint8_t before = k->last[i], now = report[i];
        if (before >= 4 && before < sizeof(usage_codes) && !holds(report, before))
            queue_key(usage_codes[before], false);
        if (now >= 4 && now < sizeof(usage_codes) && !holds(k->last, now))
            queue_key(usage_codes[now], true);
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
    struct usb_pointer sample = {pointer_x, pointer_y, wheel, pointer_down(), true};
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
    static const uint8_t codes[2] = {115, 114};
    for (unsigned k = 0; k < 2; ++k)
        if (held[k] != p->volume_held[k]) {
            p->volume_held[k] = held[k];
            queue_key(codes[k], held[k]);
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

/* How far a control is across its logical range, from 0 to
 * USER_GAMEPAD_VALUE_MAX. A bit, or a control whose range says nothing, is
 * all the way at any value but 0, whatever range its descriptor gives. */
static int32_t travel(const struct field *f, const uint8_t *report, uint32_t length) {
    int64_t value = field_value(f, report, length), span = (int64_t)f->maximum - f->minimum;
    if (span <= 0 || f->size == 1) return value ? USER_GAMEPAD_VALUE_MAX : 0;
    value -= f->minimum;
    return value <= 0      ? 0
           : value >= span ? USER_GAMEPAD_VALUE_MAX
                           : (int32_t)(value * USER_GAMEPAD_VALUE_MAX / span);
}

/* A hat switch's directions, up first and clockwise, then centred. */
static const int8_t hat_x[9] = {0, 1, 1, 1, 0, -1, -1, -1, 0},
                    hat_y[9] = {-1, -1, 0, 1, 1, 1, 0, -1, 0};

/* The pads that number their buttons as DirectInput does (vendor << 16 |
 * product): the DualShock 4, both models and its wireless adapter, the
 * DualSense, and Logitech's F310, F510 and F710 in their D mode. Their
 * sticks are X, Y, Z and Rz, the Sony pads' analogue triggers Rx and Ry. */
static const uint32_t direct_input_pads[] = {0x054c05c4, 0x054c09cc, 0x054c0ba0, 0x054c0ce6,
                                             0x046dc216, 0x046dc218, 0x046dc219};
/* The standard layout's buttons from theirs (1 first): square or X, cross
 * or A, circle or B, triangle or Y, the bumpers and triggers, select,
 * start, the sticks, then PS or Home; 0 for the directions, the hat's. */
static const uint8_t direct_input[17] = {2, 3, 1, 4, 5, 6, 7, 8, 9, 10, 11, 12, 0, 0, 0, 0, 13};

static void hid_pad_values(const struct gamepad *g, struct user_gamepad *s, const uint8_t *report,
                           uint32_t length) {
    int32_t axes[8] = {0}, buttons[USER_GAMEPAD_BUTTON_MAX] = {0};
    for (unsigned i = 0; i < 8; ++i)
        if (g->axes[i].present) axes[i] = travel(&g->axes[i], report, length);
    for (unsigned i = 0; i < USER_GAMEPAD_BUTTON_MAX; ++i)
        if (g->buttons[i].present) buttons[i] = travel(&g->buttons[i], report, length);
    unsigned direction = 8;
    if (g->hat.present) {
        /* Values outside the range (a null state) leave it centred. */
        int64_t value = (int64_t)field_value(&g->hat, report, length) - g->hat.minimum,
                positions = (int64_t)g->hat.maximum - g->hat.minimum + 1;
        if (value >= 0 && value < positions) direction = (unsigned)(value * 8 / positions);
    }
    int8_t x = hat_x[direction], y = hat_y[direction];
    if (s->flags & USER_GAMEPAD_STANDARD) {
        static const uint8_t sticks[4] = {0, 1, 2, 5};
        for (unsigned i = 0; i < 4; ++i)
            s->axes[i] =
                (int16_t)(g->axes[sticks[i]].present ? 2 * axes[sticks[i]] - USER_GAMEPAD_VALUE_MAX
                                                     : 0);
        for (unsigned i = 0; i < 17; ++i)
            s->buttons[i] = (uint16_t)(direct_input[i] ? buttons[direct_input[i] - 1] : 0);
        for (unsigned i = 0; i < 2; ++i)
            if (g->axes[3 + i].present) s->buttons[6 + i] = (uint16_t)axes[3 + i];
        s->buttons[12] = y < 0 ? USER_GAMEPAD_VALUE_MAX : 0;
        s->buttons[13] = y > 0 ? USER_GAMEPAD_VALUE_MAX : 0;
        s->buttons[14] = x < 0 ? USER_GAMEPAD_VALUE_MAX : 0;
        s->buttons[15] = x > 0 ? USER_GAMEPAD_VALUE_MAX : 0;
        return;
    }
    unsigned n = 0;
    for (unsigned i = 0; i < 8; ++i)
        if (g->axes[i].present) s->axes[n++] = (int16_t)(2 * axes[i] - USER_GAMEPAD_VALUE_MAX);
    if (g->hat.present) {
        s->axes[n++] = (int16_t)(x * USER_GAMEPAD_VALUE_MAX);
        s->axes[n] = (int16_t)(y * USER_GAMEPAD_VALUE_MAX);
    }
    for (unsigned i = 0; i < USER_GAMEPAD_BUTTON_MAX; ++i) s->buttons[i] = (uint16_t)buttons[i];
}

/* An XInput report after its type (0, the input report) and length: the
 * buttons' 16 bits (up, down, left, right, start, back, the sticks, the
 * bumpers, guide, none, A, B, X, Y), the triggers' bytes, then the sticks'
 * X and Y, signed 16-bit and up positive. */
static void xinput_values(struct user_gamepad *s, const uint8_t *r) {
    /* The standard layout's buttons' bits; the triggers' 16 is never set. */
    static const uint8_t bits[17] = {12, 13, 14, 15, 8, 9, 16, 16, 5, 4, 6, 7, 0, 1, 2, 3, 10};
    unsigned held = r[2] | r[3] << 8;
    for (unsigned i = 0; i < 17; ++i)
        s->buttons[i] = held >> bits[i] & 1 ? USER_GAMEPAD_VALUE_MAX : 0;
    s->buttons[6] = (uint16_t)(r[4] * USER_GAMEPAD_VALUE_MAX / 255);
    s->buttons[7] = (uint16_t)(r[5] * USER_GAMEPAD_VALUE_MAX / 255);
    for (unsigned i = 0; i < 4; ++i) {
        int32_t value = (int16_t)(r[6 + 2 * i] | r[7 + 2 * i] << 8);
        if (i & 1) value = -value;
        s->axes[i] = (int16_t)(value < -USER_GAMEPAD_VALUE_MAX  ? -USER_GAMEPAD_VALUE_MAX
                               : value > USER_GAMEPAD_VALUE_MAX ? USER_GAMEPAD_VALUE_MAX
                                                                : value);
    }
}

static void gamepad_report(struct gamepad *g, const uint8_t *report, uint32_t length) {
    struct user_gamepad next = g->state;
    if (g->xinput) {
        /* Other messages (the lights' and rumble's state) have other types. */
        if (length < 14 || report[0]) return;
        xinput_values(&next, report);
    } else {
        if (g->ids) {
            if (!length || report[0] != g->id) return;
            ++report;
            --length;
        }
        hid_pad_values(g, &next, report, length);
    }
    next.pressed = 0;
    for (unsigned i = 0; i < next.button_count; ++i)
        if (next.buttons[i] > PRESSED) next.pressed |= 1u << i;
    if (memcmp(&next, &g->state, sizeof(next))) {
        next.changed_us = time_us();
        g->state = next;
    }
}

static bool keyboard_is(const struct keyboard *k, const struct usb_host *host, unsigned slot) {
    return k->used && k->host == host && k->in.slot == slot;
}

static bool pointer_is(const struct pointer *p, const struct usb_host *host, unsigned slot) {
    return p->used && p->host == host && p->in.slot == slot;
}

static bool gamepad_is(const struct gamepad *g, const struct usb_host *host, unsigned slot) {
    return g->used && g->host == host && g->in.slot == slot;
}

void usb_hid_report(const struct usb_host *host, unsigned slot, uint8_t dci, const uint8_t *data,
                    uint32_t length) {
    for (unsigned i = 0; i < KEYBOARDS; ++i)
        if (keyboard_is(&keyboards[i], host, slot) && keyboards[i].in.dci == dci)
            keyboard_report(&keyboards[i], data, length);
    for (unsigned i = 0; i < POINTERS; ++i)
        if (pointer_is(&pointers[i], host, slot) && pointers[i].in.dci == dci)
            pointer_report(&pointers[i], data, length);
    for (unsigned i = 0; i < USER_GAMEPAD_MAX; ++i)
        if (gamepad_is(&gamepads[i], host, slot) && gamepads[i].in.dci == dci)
            gamepad_report(&gamepads[i], data, length);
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

/* A gamepad's control: the first of its usage, in the first report that has
 * any. An axis's usage given again takes the next axis free, so that no
 * stick is lost where a descriptor repeats one, as the cheap pads with
 * DragonRise's chip repeat Z. */
static void gamepad_field(struct gamepad *g, uint32_t usage, const struct field *field,
                          unsigned id) {
    if (g->found && id != g->id) return;
    struct field *target = 0;
    if (usage >= 0x00010030 && usage <= 0x00010037) {
        unsigned axis = usage - 0x00010030;
        while (axis < 7 && g->axes[axis].present) ++axis;
        target = &g->axes[axis];
    } else if (usage == 0x00010039) target = &g->hat;
    else if (usage > 0x00090000 && usage <= 0x00090000 + USER_GAMEPAD_BUTTON_MAX)
        target = &g->buttons[usage - 0x00090001];
    if (!target || target->present) return;
    *target = *field;
    g->id = (uint8_t)id;
    g->found = true;
}

/* First find a report with a matching pair of axes. Then read the fields
 * in that report, including buttons or wheels described before either axis.
 * Other reports may have unrelated fields at the same offsets. A gamepad's
 * controls are none of a pointer's: with g, only they are read, into g. */
static bool parse_report_fields(const uint8_t *d, unsigned n, struct pointer *p, uint8_t *axes,
                                struct gamepad *g) {
    struct globals {
        uint32_t page, size, count, id, maximum_raw;
        int32_t minimum, maximum_signed;
    } global = {0}, stack[8];
    unsigned depth = 0;
    /* The collections open, and the depth of the gamepad's among them (0:
     * outside one). */
    unsigned collections = 0, pad = 0;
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
                if (g) g->ids = true;
                else p->ids = true;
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
            if (tag == 10) { /* Collection: a pad's is an application one */
                ++collections;
                if (!pad && value == 1 && usage_count &&
                    (usages[0] == 0x00010004 || usages[0] == 0x00010005))
                    pad = collections;
            } else if (tag == 12 && collections) { /* End Collection */
                if (pad == collections) pad = 0;
                --collections;
            }
            if (tag == 8 && global.size) {
                unsigned start = offsets[global.id], room = REPORT * 8 - start;
                unsigned fields = global.count < room / global.size ? global.count : room / global.size;
                /* Every Input item occupies bits, including padding and
                 * fields too wide to decode. Only inspect fields that fit
                 * in the interrupt buffer. */
                offsets[global.id] = global.count > room / global.size ? REPORT * 8 : start + fields * global.size;
                bool constant = value & 1, variable = value & 2, relative = value & 4;
                int32_t maximum =
                    global.minimum >= 0 ? (int32_t)global.maximum_raw : global.maximum_signed;
                if (!g && !pad && !axes && !constant && !variable)
                    consumer_array(p, global.id, start, global.size, fields, global.minimum, maximum, range,
                                   usage_minimum, usage_maximum, usages, usage_count);
                for (unsigned f = 0; !constant && variable && global.size <= 32 && f < fields; ++f) {
                    uint32_t usage =
                        range ? (usage_minimum <= usage_maximum && f <= usage_maximum - usage_minimum
                                     ? usage_minimum + f
                                     : usage_maximum)
                              : usage_count ? usages[f < usage_count ? f : usage_count - 1]
                                            : 0;
                    struct field field = {(uint16_t)(start + f * global.size),
                                          (uint8_t)global.size,
                                          true,
                                          relative,
                                          global.minimum,
                                          maximum};
                    if (g || pad) {
                        if (g && pad) gamepad_field(g, usage, &field, global.id);
                        continue;
                    }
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
    return parse_report_fields(d, n, p, axes, 0) && parse_report_fields(d, n, p, 0, 0) &&
           (p->pointing || has_volume(p));
}

unsigned usb_hid_kinds(const struct usb_host *host, unsigned slot, uint8_t dci) {
    unsigned kinds = 0;
    for (unsigned i = 0; i < KEYBOARDS; ++i)
        if (keyboard_is(&keyboards[i], host, slot) && keyboards[i].in.dci == dci)
            kinds |= USB_HID_KEYBOARD;
    for (unsigned i = 0; i < POINTERS; ++i)
        if (pointer_is(&pointers[i], host, slot) && pointers[i].in.dci == dci)
            kinds |= (pointers[i].pointing ? USB_HID_POINTER : 0) |
                     (has_volume(&pointers[i]) ? USB_HID_VOLUME : 0);
    for (unsigned i = 0; i < USER_GAMEPAD_MAX; ++i)
        if (gamepad_is(&gamepads[i], host, slot) && gamepads[i].in.dci == dci)
            kinds |= USB_HID_GAMEPAD;
    return kinds;
}

unsigned usb_hid_attached(void) {
    unsigned kinds = 0;
    for (unsigned i = 0; i < KEYBOARDS; ++i)
        if (keyboards[i].used) kinds |= USB_HID_KEYBOARD;
    for (unsigned i = 0; i < POINTERS; ++i)
        if (pointers[i].used)
            kinds |= (pointers[i].pointing ? USB_HID_POINTER : 0) |
                     (has_volume(&pointers[i]) ? USB_HID_VOLUME : 0);
    for (unsigned i = 0; i < USER_GAMEPAD_MAX; ++i)
        if (gamepads[i].used) kinds |= USB_HID_GAMEPAD;
    return kinds;
}

/* A pad's USB ids and its product string in US English, as UTF-8 (a
 * surrogate pair's halves as '?'), into report_descriptor, which DMA
 * reaches. */
static void gamepad_identify(struct gamepad *g, unsigned slot) {
    uint8_t *d = report_descriptor;
    if (!g->host->control(slot, 0x80, 6, 0x0100, 0, d, 18, 200000) || d[1] != 1) return;
    g->state.vendor = (uint16_t)(d[8] | d[9] << 8);
    g->state.product = (uint16_t)(d[10] | d[11] << 8);
    uint8_t index = d[15];
    if (!index || !g->host->control(slot, 0x80, 6, 0x0300 | index, 0x0409, d, 255, 200000) ||
        d[1] != 3)
        return;
    static const uint8_t lead[4] = {0, 0, 0xc0, 0xe0};
    char *name = g->state.name;
    for (unsigned at = 2, length = 0; at + 1 < d[0]; at += 2) {
        unsigned c = d[at] | d[at + 1] << 8;
        if (c >= 0xd800 && c < 0xe000) c = '?';
        unsigned bytes = c < 0x80 ? 1 : c < 0x800 ? 2 : 3;
        if (!c || length + bytes > USER_GAMEPAD_NAME_MAX) break;
        name[length] = (char)(lead[bytes] | c >> 6 * (bytes - 1));
        for (unsigned i = 1; i < bytes; ++i)
            name[length + i] = (char)(0x80 | (c >> 6 * (bytes - 1 - i) & 0x3f));
        length += bytes;
    }
}

/* A report's transfer: the endpoint's packet, at most a report buffer. */
static uint32_t transfer_length(const struct usb_endpoint *in) {
    return in->max_packet && in->max_packet < REPORT ? in->max_packet : REPORT;
}

/* A pad found: its ids, its layout, how many controls it reports, and its
 * reports. */
static bool gamepad_start(struct gamepad *g, unsigned slot) {
    struct user_gamepad *s = &g->state;
    gamepad_identify(g, slot);
    uint32_t id = (uint32_t)s->vendor << 16 | s->product;
    bool standard = g->xinput;
    for (unsigned i = 0; i < sizeof(direct_input_pads) / sizeof(*direct_input_pads); ++i)
        standard |= id == direct_input_pads[i];
    if (standard) {
        s->axis_count = 4;
        s->button_count = 17;
    } else {
        for (unsigned i = 0; i < 8; ++i) s->axis_count += g->axes[i].present;
        s->axis_count += g->hat.present ? 2 : 0;
        for (unsigned i = 0; i < USER_GAMEPAD_BUTTON_MAX; ++i)
            if (g->buttons[i].present) s->button_count = (uint16_t)(i + 1);
    }
    s->flags = USER_GAMEPAD_CONNECTED | (standard ? USER_GAMEPAD_STANDARD : 0);
    s->changed_us = time_us();
    g->used = true;
    return g->host->interrupt_in(&g->in, g->report, transfer_length(&g->in)) || (g->used = false);
}

bool usb_hid_attach(const struct usb_host *host, unsigned slot, unsigned interface,
                    uint8_t protocol, const struct usb_endpoint *in, uint16_t report_length) {
    struct gamepad *g = 0;
    for (unsigned i = 0; i < USER_GAMEPAD_MAX && !g; ++i)
        if (!gamepads[i].used) g = &gamepads[i];
    if (protocol == USB_HID_XINPUT) {
        if (!g) return false;
        *g = (struct gamepad){.host = host, .in = *in, .xinput = true};
        /* No HID requests. Some other makers' pads report only after this
         * request of Windows' driver, as Linux's xpad has found. */
        (void)host->control(slot, 0xc1, 0x01, 0x0100, (uint16_t)interface, report_descriptor, 20,
                            200000);
        return gamepad_start(g, slot);
    }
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
    bool pad = false;
    if (g) {
        *g = (struct gamepad){.host = host, .in = *in};
        pad = parse_report_fields(report_descriptor, report_length, 0, 0, g) && g->found;
    }
    struct pointer *p = 0;
    for (unsigned i = 0; i < POINTERS && !p; ++i)
        if (!pointers[i].used) p = &pointers[i];
    if (p) {
        *p = (struct pointer){.host = host, .in = *in};
        p->used = parse_report(report_descriptor, report_length, p);
        /* The report protocol, which the descriptor describes. */
        if (p->used) (void)host->control(slot, 0x21, 0x0b, 1, (uint16_t)interface, 0, 0, 200000);
    }
    if (pad) {
        /* A pointer or volume keys in collections beside the pad's take their
         * reports from its transfer. */
        if (!gamepad_start(g, slot) && p) p->used = false;
        return g->used;
    }
    if (!p || !p->used) return false;
    return host->interrupt_in(&p->in, p->report, transfer_length(in)) || (p->used = false);
}

void usb_hid_detach(const struct usb_host *host, unsigned slot) {
    usb_hid_detach_endpoint(host, slot, 0);
}

/* DCI zero matches every endpoint on the device. */
void usb_hid_detach_endpoint(const struct usb_host *host, unsigned slot, uint8_t dci) {
    for (unsigned i = 0; i < KEYBOARDS; ++i)
        if (keyboard_is(&keyboards[i], host, slot) && (!dci || keyboards[i].in.dci == dci)) {
            keyboards[i].used = false;
            key_reset = true;
        }
    for (unsigned i = 0; i < POINTERS; ++i)
        if (pointer_is(&pointers[i], host, slot) && (!dci || pointers[i].in.dci == dci)) {
            pointers[i].used = false;
            static const uint8_t codes[2] = {115, 114};
            for (unsigned k = 0; k < 2; ++k)
                if (pointers[i].volume_held[k]) queue_key(codes[k], false);
            if (pointers[i].button_held && !pointer_down()) push_sample(0);
        }
    for (unsigned i = 0; i < USER_GAMEPAD_MAX; ++i)
        if (gamepad_is(&gamepads[i], host, slot) && (!dci || gamepads[i].in.dci == dci))
            gamepads[i].used = false;
}

void usb_gamepad_read(struct user_gamepad *pads, unsigned count) {
    for (unsigned i = 0; i < count && i < USER_GAMEPAD_MAX; ++i)
        pads[i] = gamepads[i].used ? gamepads[i].state : (struct user_gamepad){0};
}

void usb_hid_key(uint8_t code, bool down) { queue_key(code, down); }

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

/* As kernel/input.c's keyboard: modifiers from the keys held, Caps Lock
 * toggled on its press, and the last key repeated after 450 ms every 40. */
static struct {
    bool pressed[256], caps;
    unsigned repeat_key;
    uint64_t repeat_at;
} keys;

static unsigned modifiers(void) {
    return ((keys.pressed[42] || keys.pressed[54]) ? USER_KEY_SHIFT : 0) |
           ((keys.pressed[29] || keys.pressed[97]) ? USER_KEY_CTRL : 0) |
           ((keys.pressed[56] || keys.pressed[100]) ? USER_KEY_ALT : 0) |
           ((keys.pressed[125] || keys.pressed[126]) ? USER_KEY_META : 0) |
           (keys.caps ? USER_KEY_CAPS_LOCK : 0);
}

static bool repeatable(unsigned key) {
    return key != 42 && key != 54 && key != 29 && key != 97 && key != 56 && key != 100 &&
           key != 125 && key != 126 && key != 58 && key != 69 && key != 70;
}

static bool key_transition(struct user_event *event, unsigned code, unsigned value) {
    bool was = keys.pressed[code], down = value != 0, repeat = down && was;
    if ((!down && !was) || (value == 2 && !was) || (repeat && !repeatable(code))) return false;
    keys.pressed[code] = down;
    if (code == 58 && down && !was) keys.caps = !keys.caps;
    if (down && repeatable(code)) {
        keys.repeat_key = code;
        keys.repeat_at = time_us() + (repeat ? 40000 : 450000);
    } else if (!down && keys.repeat_key == code) keys.repeat_key = 0;
    *event = (struct user_event){.type = USER_EVENT_KEY,
                                 .flags = (down ? USER_EVENT_DOWN : 0) |
                                          (repeat ? USER_EVENT_REPEAT : 0),
                                 .modifiers = modifiers(),
                                 .code = code};
    return true;
}

bool usb_keyboard_poll(struct user_event *event) {
    if (key_reset) {
        key_reset = false;
        key_head = key_tail = 0;
        memset(&keys, 0, sizeof(keys));
        *event = (struct user_event){.type = USER_EVENT_RESET};
        return true;
    }
    while (key_head != key_tail) {
        unsigned code = key_queue[key_head].code, down = key_queue[key_head].down;
        key_head = (key_head + 1) % KEY_QUEUE;
        if (key_transition(event, code, down)) return true;
    }
    if (keys.repeat_key && time_us() >= keys.repeat_at)
        return key_transition(event, keys.repeat_key, 2);
    return false;
}
