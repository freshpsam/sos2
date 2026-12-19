#include "ehci.h"
#include "usb_host.h"
#include "platform.h"

/* USB host on EHCI (include/ehci.h), polled. Control transfers run alone on
 * the asynchronous schedule: one queue head, its list's head, takes each
 * request's setup, data and status transfer descriptors while the schedule
 * is enabled, and the schedule stops after it, as U-Boot's ehci-hcd does, so
 * the head is never changed while the controller may hold it. Interrupt IN
 * endpoints are queue heads on the periodic schedule, polled every frame:
 * each frame list entry points to an idle head queue head, which links to
 * them. Each has one transfer descriptor whose next pointer is itself: once
 * it completes, the controller finds it inactive at every poll until it is
 * filled again with its Active bit set last, and the data toggle stays in the
 * queue head (EHCI 1.0: 4.10.2, advancing the queue). Low- and full-speed
 * devices on a ChipIdea core's root port go through its own transaction
 * translator, as Linux's ehci-q.c addresses it: the root port's number, hub
 * address 0, interrupt endpoints started in microframe 0 and completed in 2
 * to 4 (4.12.2). Structures are static and uncached (docs/architecture.md);
 * queue heads and descriptors have room for the 64-bit forms (appendix B),
 * whose upper halves stay 0.
 * https://www.intel.com/content/dam/www/public/us/en/documents/technical-specifications/ehci-specification-for-usb.pdf
 * USB 2.0 7.1.7.3 and 7.1.7.5: the attach debounce, the 50 ms root port
 * reset and the 10 ms recovery. */
enum {
    /* Operational registers, from the capability length on. */
    USBCMD = 0x00,
    USBSTS = 0x04,
    USBINTR = 0x08,
    CTRLDSSEGMENT = 0x10,
    PERIODICLISTBASE = 0x14,
    ASYNCLISTADDR = 0x18,
    PORTSC = 0x44,
    USBMODE = 0x68, /* ChipIdea's, at 0x1a8 */
    CMD_RUN = 1u << 0,
    CMD_RESET = 1u << 1,
    CMD_PERIODIC = 1u << 4,
    CMD_ASYNC = 1u << 5,
    CMD_ITC_1 = 1u << 16,
    CMD_KEPT_OUT = 0x00ff0fff, /* the threshold, park mode, schedules, reset and run */
    STS_ERROR = 1u << 4, /* host system error */
    STS_HALTED = 1u << 12,
    STS_PERIODIC = 1u << 14,
    STS_ASYNC = 1u << 15,
    STS_ACK = 0x3f,
    PORT_CONNECTED = 1u << 0,
    PORT_CONNECT_CHANGE = 1u << 1,
    PORT_ENABLED = 1u << 2,
    PORT_ENABLE_CHANGE = 1u << 3,
    PORT_OVERCURRENT_CHANGE = 1u << 5,
    PORT_RESET = 1u << 8,
    PORT_POWER = 1u << 12,
    PORT_CHANGES = PORT_CONNECT_CHANGE | PORT_ENABLE_CHANGE | PORT_OVERCURRENT_CHANGE,
    MODE_HOST = 3,
    /* Links, queue heads and transfer descriptors. */
    TERMINATE = 1,
    TYPE_QH = 1u << 1,
    TOKEN_ACTIVE = 1u << 7,
    TOKEN_HALTED = 1u << 6,
    TOKEN_IOC = 1u << 15,
    TOKEN_TOGGLE = 1u << 31,
    PID_OUT = 0,
    PID_IN = 1,
    PID_SETUP = 2,
    QH_TOGGLE_FROM_QTD = 1u << 14,
    QH_HEAD = 1u << 15,
    QH_CONTROL = 1u << 27, /* a low- or full-speed control endpoint */
    QH_MULT_1 = 1u << 30,
    /* Waits. */
    HALT_US = 20000,
    RESET_US = 250000,
    SCHEDULE_US = 20000,
    DEBOUNCE_US = 100000,
    PORT_RESET_US = 50000,
    PORT_RECOVERY_US = 10000,
    /* Sizes. */
    PORTS = 4,
    ENDPOINTS = 2, /* interrupt IN endpoints a device */
    FRAMES = 1024,
    CONTROL = 512,
    REPORT = 64,
    ERRORS = 8, /* failed polls in a row before an endpoint is given up */
};

struct qtd {
    volatile uint32_t next, alternate, token, buffer[5], buffer_high[5];
    uint32_t pad[3];
} __attribute__((aligned(32)));

struct qh {
    volatile uint32_t link, endpoint, capabilities, current;
    volatile uint32_t next, alternate, token, buffer[5], buffer_high[5];
    uint32_t pad[7];
} __attribute__((aligned(32)));

_Static_assert(sizeof(struct qtd) == 64 && sizeof(struct qh) == 96, "EHCI structure layout");

static uint32_t frames[FRAMES] __attribute__((aligned(4096)));
static struct qh control_qh, periodic_qh, interrupt_qhs[PORTS][ENDPOINTS];
static struct qtd control_qtds[3], interrupt_qtds[PORTS][ENDPOINTS];
static uint8_t setup_packet[8] __attribute__((aligned(32)));
static uint8_t control_data[CONTROL] __attribute__((aligned(64)));
static uint8_t reports[PORTS][ENDPOINTS][REPORT] __attribute__((aligned(64)));

struct endpoint {
    bool used, armed;
    uint8_t dci;
    uint32_t length;
    unsigned errors;
};

struct device {
    bool used, failed;
    uint8_t address;
    uint16_t packet;
    enum usb_speed speed;
    struct endpoint in[ENDPOINTS];
};

static struct {
    uintptr_t capabilities, operational;
    bool running;
    unsigned ports;
    const char *problem;
    uint64_t settle[PORTS + 1];
    struct device devices[PORTS + 1]; /* by port, which is also the slot and address */
} hc;

static uint32_t read(unsigned reg) {
    uint32_t value = mmio_read32(hc.operational + reg);
    barrier();
    return value;
}

static void write(unsigned reg, uint32_t value) {
    barrier();
    mmio_write32(hc.operational + reg, value);
    barrier();
}

static bool wait_status(uint32_t mask, uint32_t value, uint32_t limit_us) {
    for (uint64_t start = time_us(); (read(USBSTS) & mask) != value;)
        if (time_us() - start >= limit_us) return false;
    return true;
}

static uint32_t address_of(const volatile void *p) { return (uint32_t)(uintptr_t)p; }

static struct device *device(unsigned slot) {
    return slot && slot <= hc.ports && hc.devices[slot].used ? &hc.devices[slot] : 0;
}

static unsigned speed_code(enum usb_speed speed) {
    return speed == USB_HIGH_SPEED ? 2 : speed == USB_LOW_SPEED ? 1 : 0;
}

/* A descriptor's buffer: its first page with the offset, then the next
 * four pages, as far as the controller may need them. */
static void buffer(volatile struct qtd *t, const void *data) {
    uint32_t at = address_of(data);
    t->buffer[0] = at;
    for (unsigned i = 1; i < 5; ++i) t->buffer[i] = (at & ~0xfffu) + i * 0x1000;
    for (unsigned i = 0; i < 5; ++i) t->buffer_high[i] = 0;
}

static void transfer(volatile struct qtd *t, unsigned pid, const void *data, uint32_t length,
                     bool toggle, bool ioc, uint32_t next) {
    t->next = next;
    t->alternate = TERMINATE;
    buffer(t, data ? data : control_data);
    t->token = (toggle ? TOKEN_TOGGLE : 0) | length << 16 | (ioc ? TOKEN_IOC : 0) | 3u << 10 |
               pid << 8 | TOKEN_ACTIVE;
}

/* The queue head's overlay emptied, pointing at its first descriptor. */
static void overlay(volatile struct qh *q, uint32_t first) {
    q->current = 0;
    q->next = first;
    q->alternate = TERMINATE;
    q->token = 0;
    for (unsigned i = 0; i < 5; ++i) q->buffer[i] = q->buffer_high[i] = 0;
}

/* Addressing the device: its address, speed and, below high speed, the
 * ChipIdea's root transaction translator (hub 0, the root port). */
static uint32_t endpoint_word(const struct device *d, unsigned number, uint16_t packet) {
    return d->address | number << 8 | speed_code(d->speed) << 12 | (uint32_t)(packet & 0x7ff) << 16;
}

static uint32_t translator(const struct device *d, unsigned port) {
    return d->speed == USB_HIGH_SPEED ? 0 : (uint32_t)port << 23;
}

static bool control(unsigned slot, uint8_t type, uint8_t request, uint16_t value, uint16_t index,
                    void *data, uint16_t length, uint32_t timeout_us) {
    struct device *d = device(slot);
    if (!d || length > CONTROL || (length && !data)) return false;
    bool in = type & 0x80;
    /* A device may answer short: what it leaves out reads as zeros, not as
     * an earlier device's bytes. */
    if (in && length) memset(data, 0, length);
    setup_packet[0] = type;
    setup_packet[1] = request;
    setup_packet[2] = (uint8_t)value;
    setup_packet[3] = (uint8_t)(value >> 8);
    setup_packet[4] = (uint8_t)index;
    setup_packet[5] = (uint8_t)(index >> 8);
    setup_packet[6] = (uint8_t)length;
    setup_packet[7] = (uint8_t)(length >> 8);
    if (!in && length) memcpy(control_data, data, length);
    volatile struct qtd *setup = &control_qtds[0], *stage = &control_qtds[1],
                        *status = &control_qtds[2];
    transfer(status, length && in ? PID_OUT : PID_IN, 0, 0, true, true, TERMINATE);
    if (length) transfer(stage, in ? PID_IN : PID_OUT, control_data, length, true, false,
                         address_of(status));
    transfer(setup, PID_SETUP, setup_packet, 8, false, false,
             address_of(length ? stage : status));
    volatile struct qh *q = &control_qh;
    q->link = address_of(q) | TYPE_QH;
    q->endpoint = endpoint_word(d, 0, d->packet) | QH_TOGGLE_FROM_QTD | QH_HEAD |
                  (d->speed != USB_HIGH_SPEED ? QH_CONTROL : 0);
    q->capabilities = QH_MULT_1 | translator(d, slot);
    overlay(q, address_of(setup));
    write(ASYNCLISTADDR, address_of(q));
    write(USBCMD, read(USBCMD) | CMD_ASYNC);
    bool done = false, ran = wait_status(STS_ASYNC, STS_ASYNC, SCHEDULE_US);
    for (uint64_t start = time_us(); ran;) {
        uint32_t a = setup->token, b = length ? stage->token : 0, c = status->token;
        if ((a | b | c) & TOKEN_HALTED) break;
        if (!(c & TOKEN_ACTIVE)) {
            done = true;
            break;
        }
        if (time_us() - start >= timeout_us) break;
    }
    write(USBCMD, read(USBCMD) & ~(uint32_t)CMD_ASYNC);
    if (!wait_status(STS_ASYNC, 0, SCHEDULE_US)) {
        hc.problem = "controller did not stop";
        return false;
    }
    if (!done) return false;
    barrier();
    if (in && length) {
        uint32_t left = (stage->token >> 16) & 0x7fff;
        memcpy(data, control_data, left < length ? length - left : 0);
    }
    return true;
}

static void addressed(unsigned slot, uint8_t address, uint16_t packet) {
    struct device *d = device(slot);
    if (!d) return;
    d->address = address;
    d->packet = packet;
}

static struct endpoint *endpoint(unsigned slot, uint8_t dci, unsigned *index) {
    struct device *d = device(slot);
    for (unsigned i = 0; d && i < ENDPOINTS; ++i)
        if (d->in[i].used && d->in[i].dci == dci) {
            *index = i;
            return &d->in[i];
        }
    return 0;
}

/* The endpoint's descriptor filled again, its Active bit last. */
static void arm(unsigned slot, unsigned i) {
    struct endpoint *e = &hc.devices[slot].in[i];
    volatile struct qtd *t = &interrupt_qtds[slot - 1][i];
    t->next = address_of(t);
    t->alternate = TERMINATE;
    buffer(t, reports[slot - 1][i]);
    barrier();
    t->token = e->length << 16 | TOKEN_IOC | 3u << 10 | PID_IN << 8 | TOKEN_ACTIVE;
    barrier();
    e->armed = true;
}

static bool open_in(unsigned slot, uint8_t dci, uint16_t max_packet, uint8_t interval) {
    (void)interval; /* every frame: a HID device answers a poll it has nothing for with NAK */
    struct device *d = device(slot);
    unsigned existing;
    if (!d || dci < 3 || !(dci & 1) || !max_packet || endpoint(slot, dci, &existing)) return false;
    for (unsigned i = 0; i < ENDPOINTS; ++i) {
        struct endpoint *e = &d->in[i];
        if (e->used) continue;
        *e = (struct endpoint){.used = true, .dci = dci};
        volatile struct qh *q = &interrupt_qhs[slot - 1][i];
        volatile struct qtd *t = &interrupt_qtds[slot - 1][i];
        t->token = 0;
        t->next = address_of(t);
        t->alternate = TERMINATE;
        q->endpoint = endpoint_word(d, dci / 2u, max_packet);
        q->capabilities = QH_MULT_1 | translator(d, slot) | 0x01 |
                          (d->speed == USB_HIGH_SPEED ? 0 : 0x1cu << 8);
        overlay(q, address_of(t));
        /* Linked in behind the idle head, its own link first. */
        q->link = periodic_qh.link;
        barrier();
        periodic_qh.link = address_of(q) | TYPE_QH;
        barrier();
        return true;
    }
    return false;
}

static bool interrupt_in(const struct usb_endpoint *e, void *data, uint32_t length) {
    (void)data; /* reports land in this driver's buffers, then go to usb_hid_report */
    unsigned i;
    struct endpoint *s = endpoint(e->slot, e->dci, &i);
    if (!s || !length) return false;
    s->length = length < REPORT ? length : REPORT;
    arm(e->slot, i);
    return true;
}

/* An endpoint's queue head taken out of the periodic schedule. */
static void unlink_qh(unsigned port, unsigned i) {
    uint32_t self = address_of(&interrupt_qhs[port - 1][i]) | TYPE_QH;
    volatile struct qh *before = &periodic_qh;
    for (unsigned hops = 0; hops <= PORTS * ENDPOINTS && !(before->link & TERMINATE); ++hops) {
        if (before->link == self) {
            before->link = interrupt_qhs[port - 1][i].link;
            break;
        }
        before = (volatile struct qh *)(uintptr_t)(before->link & ~0x1fu);
    }
}

/* An endpoint whose interface did not attach let go: its queue head
 * unlinked, then two frames for the controller to have left it before
 * open_in links it again. */
static void close_in(unsigned slot, uint8_t dci) {
    unsigned i;
    struct endpoint *e = endpoint(slot, dci, &i);
    if (!e) return;
    unlink_qh(slot, i);
    barrier();
    delay_us(2000);
    *e = (struct endpoint){0};
}

static const struct usb_host host = {control, interrupt_in, addressed, open_in, close_in};

/* The device on a port let go: its queue heads unlinked, then two frames
 * for the controller to have left them. */
static void release(unsigned port) {
    struct device *d = &hc.devices[port];
    if (!d->used) return;
    usb_hid_detach(&host, port);
    for (unsigned i = 0; i < ENDPOINTS; ++i)
        if (d->in[i].used) unlink_qh(port, i);
    barrier();
    delay_us(2000);
    *d = (struct device){0};
}

static uint32_t port_read(unsigned port) { return read(PORTSC + 4 * (port - 1)); }

/* PORTSC written without clearing a change it did not mean to. */
static void port_write(unsigned port, uint32_t value) {
    write(PORTSC + 4 * (port - 1), value & ~(uint32_t)PORT_CHANGES);
}

static const char *attach(unsigned port) {
    port_write(port, (port_read(port) & ~(uint32_t)PORT_ENABLED) | PORT_RESET);
    delay_us(PORT_RESET_US);
    port_write(port, port_read(port) & ~(uint32_t)PORT_RESET);
    for (uint64_t start = time_us(); port_read(port) & PORT_RESET;)
        if (time_us() - start >= PORT_RESET_US) return "its port did not finish the reset";
    delay_us(2000);
    uint32_t status = port_read(port);
    if (!(status & PORT_CONNECTED)) return "it went during its reset";
    if (!(status & PORT_ENABLED)) return "its port did not enable after the reset";
    delay_us(PORT_RECOVERY_US);
    unsigned code = (status >> 26) & 3;
    enum usb_speed speed = code == 2 ? USB_HIGH_SPEED : code == 1 ? USB_LOW_SPEED : USB_FULL_SPEED;
    struct device *d = &hc.devices[port];
    *d = (struct device){.used = true, .speed = speed, .packet = 8};
    return usb_enumerate(&host, port, (uint8_t)port, speed);
}

static void port_poll(unsigned port) {
    uint32_t status = port_read(port);
    struct device *d = &hc.devices[port];
    if (status & PORT_CHANGES) write(PORTSC + 4 * (port - 1), status);
    bool connected = status & PORT_CONNECTED;
    /* Gone, replaced, or its port disabled by an error: let go. */
    if (d->used && (!connected || (status & PORT_CONNECT_CHANGE) ||
                    ((status & PORT_ENABLE_CHANGE) && !(status & PORT_ENABLED)))) {
        release(port);
        if (!connected) hc.problem = 0;
    }
    if (!connected || d->used) {
        hc.settle[port] = 0;
        return;
    }
    uint64_t now = time_us();
    if (!hc.settle[port]) {
        hc.settle[port] = now + DEBOUNCE_US;
        return;
    }
    if (now < hc.settle[port]) return;
    hc.settle[port] = 0;
    const char *failed = attach(port);
    hc.problem = failed;
    if (failed) {
        usb_hid_detach(&host, port);
        /* Kept as a failed device until it goes, not tried again. */
        hc.devices[port].used = hc.devices[port].failed = true;
    }
}

static void endpoint_poll(unsigned slot, unsigned i) {
    struct endpoint *e = &hc.devices[slot].in[i];
    if (!e->used || !e->armed) return;
    volatile struct qtd *t = &interrupt_qtds[slot - 1][i];
    uint32_t token = t->token;
    if (token & TOKEN_ACTIVE) return;
    barrier();
    e->armed = false;
    /* Only a halt fails it: a transaction error the controller retried
     * (CERR) stays marked on a descriptor that then completed (EHCI 1.0,
     * table 3-16), as Linux's qtd_copy_status reads it. */
    if (token & TOKEN_HALTED) {
        /* The queue head halted with it: arm the replacement qTD completely
         * before clearing TOKEN_HALTED in the live QH overlay. */
        volatile struct qh *q = &interrupt_qhs[slot - 1][i];
        if (++e->errors >= ERRORS) {
            usb_hid_detach_endpoint(&host, slot, e->dci);
            hc.problem = "it stopped answering";
            return;
        }
        if (hc.devices[slot].used && e->used) {
            arm(slot, i);
            q->next = address_of(t);
            barrier();
            q->token &= TOKEN_TOGGLE;
            barrier();
        }
        return;
    } else {
        e->errors = 0;
        uint32_t left = (token >> 16) & 0x7fff;
        usb_hid_report(&host, slot, e->dci, reports[slot - 1][i],
                       left < e->length ? e->length - left : 0);
    }
    if (hc.devices[slot].used && e->used) arm(slot, i);
}

const char *ehci_start(const struct ehci_board *board) {
    if (hc.running) return 0;
    if (!board || !board->capabilities) return "no controller";
    memset(&hc, 0, sizeof(hc));
    hc.capabilities = board->capabilities;
    uint32_t first = mmio_read32(hc.capabilities);
    if (!(first & 0xff) || (first >> 16) < 0x0095) return "the controller does not answer as EHCI";
    hc.operational = hc.capabilities + (first & 0xff);
    uint32_t parameters = mmio_read32(hc.capabilities + 4);
    hc.ports = parameters & 15;
    if (!hc.ports) return "the controller has no ports";
    if (hc.ports > PORTS) hc.ports = PORTS;
    /* Stopped, and halted first unless the core is not a host yet (its
     * device mode does not report halting): as Linux's ehci_halt. */
    write(USBINTR, 0);
    write(USBCMD, read(USBCMD) & ~(uint32_t)CMD_RUN);
    if ((read(USBMODE) & 3) == MODE_HOST && !wait_status(STS_HALTED, STS_HALTED, HALT_US))
        return "the controller did not halt";
    write(USBCMD, CMD_RESET);
    for (uint64_t start = time_us(); read(USBCMD) & CMD_RESET;)
        if (time_us() - start >= RESET_US) return "the controller did not reset";
    write(USBMODE, (read(USBMODE) & ~3u) | MODE_HOST);
    if ((read(USBMODE) & 3) != MODE_HOST) return "the controller did not take host mode";
    if (board->after_reset) board->after_reset();
    /* The idle head of the periodic schedule: polled every frame, with no
     * descriptor to run, and the interrupt queue heads behind it. */
    periodic_qh.link = TERMINATE;
    periodic_qh.endpoint = 2u << 12 | 64u << 16;
    periodic_qh.capabilities = QH_MULT_1 | 0x01;
    overlay(&periodic_qh, TERMINATE);
    for (unsigned i = 0; i < FRAMES; ++i) frames[i] = address_of(&periodic_qh) | TYPE_QH;
    control_qh.link = address_of(&control_qh) | TYPE_QH;
    control_qh.endpoint = QH_HEAD;
    overlay(&control_qh, TERMINATE);
    if (mmio_read32(hc.capabilities + 8) & 1) write(CTRLDSSEGMENT, 0);
    write(USBINTR, 0);
    write(PERIODICLISTBASE, address_of(frames));
    write(ASYNCLISTADDR, address_of(&control_qh));
    /* Bits EHCI leaves to the core kept: the Qualcomm ChipIdea's session
     * valid (bit 25), which the board's setup may have set. */
    write(USBCMD, (read(USBCMD) & ~(uint32_t)CMD_KEPT_OUT) | CMD_ITC_1 | CMD_PERIODIC | CMD_RUN);
    if (!wait_status(STS_HALTED, 0, HALT_US)) return "the controller did not run";
    for (unsigned port = 1; port <= hc.ports; ++port)
        if (parameters & 1u << 4) port_write(port, port_read(port) | PORT_POWER);
    hc.running = true;
    return 0;
}

void ehci_stop(void) {
    if (!hc.running) return;
    for (unsigned port = 1; port <= hc.ports; ++port) release(port);
    write(USBCMD, read(USBCMD) & ~(uint32_t)(CMD_RUN | CMD_PERIODIC | CMD_ASYNC));
    (void)wait_status(STS_HALTED, STS_HALTED, HALT_US);
    hc.running = false;
    hc.problem = 0;
}

const char *ehci_problem(void) { return hc.problem; }

bool ehci_device_working(void) {
    for (unsigned port = 1; hc.running && port <= hc.ports; ++port)
        if (hc.devices[port].used && !hc.devices[port].failed) return true;
    return false;
}

void ehci_poll(void) {
    if (!hc.running) return;
    uint32_t status = read(USBSTS);
    if (status & STS_ACK) write(USBSTS, status & STS_ACK);
    if (status & STS_ERROR) {
        ehci_stop();
        hc.problem = "the controller stopped on a bus error";
        return;
    }
    for (unsigned port = 1; port <= hc.ports; ++port) {
        port_poll(port);
        struct device *d = &hc.devices[port];
        if (!d->used || d->failed) continue;
        for (unsigned i = 0; i < ENDPOINTS; ++i) endpoint_poll(port, i);
    }
}
