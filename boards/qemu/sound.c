#include "audio/audio.h"
#include "platform.h"
#include "virtio.h"

/* QEMU's sound, virtio's (section 5.14). One output stream, S16 stereo at
 * 48 kHz, gets the mixer's frames in periods of up to 10 ms, at most four
 * queued at a time; control requests go one at a time. The event and capture
 * queues stay unconfigured: nothing here records or uses the device's events
 * (QEMU sends none). */
enum {
    CONTROL = 0, /* queues */
    TX = 2,
    QUEUE_SIZE = 8,
    PERIOD_FRAMES = USER_AUDIO_RATE / 100,
    PERIOD_BYTES = PERIOD_FRAMES * sizeof(struct audio_frame),
    PERIODS = QUEUE_SIZE / 2, /* two descriptors each */
    /* A short period waits while the device holds this much: a writer that
     * keeps up in small pieces then hears no gaps. */
    LOW_WATER = 2 * PERIOD_FRAMES,
    /* The device takes periods into a buffer of its own before playing them,
     * and stopping it would cut that short: it stops only once nothing was
     * queued for this long. */
    STOP_DELAY_US = 250000,
    TIMEOUT_US = 1000000,
    STREAM_LIMIT = 16, /* streams asked about */
    R_PCM_INFO = 0x100,
    R_PCM_SET_PARAMS = 0x101,
    R_PCM_PREPARE = 0x102,
    R_PCM_START = 0x104,
    R_PCM_STOP = 0x105,
    S_OK = 0x8000,
    OUTPUT = 0,
    FORMAT_S16 = 5,
    RATE_48000 = 7
};

_Static_assert(USER_AUDIO_RATE == 48000 && USER_AUDIO_CHANNELS == 2, "the stream's format");

static struct virtio_queue control, tx;

/* struct virtio_snd_pcm_hdr, virtio_snd_query_info and virtio_snd_pcm_set_params. */
static union {
    struct {
        uint32_t code, stream;
    } pcm;

    struct {
        uint32_t code, start, count, size;
    } info;

    struct {
        uint32_t code, stream, buffer_bytes, period_bytes, features;
        uint8_t channels, format, rate, padding;
    } params;
} request __attribute__((aligned(16)));

/* The status, then PCM_INFO's struct virtio_snd_pcm_info, whose 64-bit masks
 * are not 8-byte aligned here. */
static volatile struct {
    uint32_t code, hda_fn_nid, features, formats[2], rates[2];
    uint8_t direction, channels_min, channels_max, padding[5];
} reply __attribute__((aligned(16)));

/* A period: struct virtio_snd_pcm_xfer and the frames, which the device
 * reads, then struct virtio_snd_pcm_status, which it writes. */
static struct {
    uint32_t stream;
    struct audio_frame frames[PERIOD_FRAMES];
} periods[PERIODS] __attribute__((aligned(16)));

static volatile struct {
    uint32_t status, latency;
} results[PERIODS];

static uint32_t lengths[PERIODS]; /* a queued period's frames; 0: free */
static uintptr_t device;
static uint32_t stream, held; /* held: frames queued in the device */
static unsigned answer_bytes; /* of the control request under way; 0: none */
static uint64_t filled_at;

static enum { STOPPED, STARTING, RUNNING, STOPPING } state;

static bool fail(void) {
    virtio_stop(&device);
    held = 0;
    return false;
}

static void ask(unsigned bytes, unsigned answer) {
    reply.code = 0;
    answer_bytes = answer;
    virtio_ask(&control, (struct virtio_part[]){{&request, bytes, false}, {&reply, answer, true}},
               2);
}

static void pcm(uint32_t code) {
    request.pcm.code = code;
    request.pcm.stream = stream;
    ask(sizeof(request.pcm), sizeof(reply.code));
}

/* 1: the request succeeded, 0: no answer yet, -1: failed, and the device
 * is stopped. */
static int answered(void) {
    int result = virtio_answered(&control, answer_bytes, TIMEOUT_US);
    if (!result) return 0;
    answer_bytes = 0;
    if (result > 0 && reply.code == S_OK) return 1;
    fail();
    return -1;
}

/* At start-up only: waits for the answer. */
static bool finished(void) {
    int result;
    while (!(result = answered())) { }
    return result > 0;
}

static uint32_t latency(void) { return held; }

/* Takes back the periods the device has finished with. */
static bool reclaim(void) {
    uint32_t written;
    int id;
    while ((id = virtio_take(&tx, &written)) >= 0) {
        unsigned slot = (unsigned)id / 2;
        if (written != sizeof(results[0]) || results[slot].status != S_OK) return false;
        held -= lengths[slot];
        lengths[slot] = 0;
    }
    return id == VIRTIO_NONE;
}

/* Queues the mixer's frames in the free periods: whole periods, or what
 * there is once the device runs low. */
static bool fill(void) {
    bool queued = false;
    for (unsigned slot = 0; slot < PERIODS; ++slot) {
        if (lengths[slot]) continue;
        uint32_t n = audio_ready();
        if (!n || (n < PERIOD_FRAMES && held >= LOW_WATER)) break;
        if (n > PERIOD_FRAMES) n = PERIOD_FRAMES;
        audio_mix(periods[slot].frames, n, false);
        uint32_t bytes = sizeof(periods[slot].stream) + n * sizeof(struct audio_frame);
        virtio_offer(&tx, 2 * slot,
                     (struct virtio_part[]){{&periods[slot], bytes, false},
                                            {&results[slot], sizeof(results[slot]), true}},
                     2);
        lengths[slot] = n;
        held += n;
        queued = true;
    }
    if (queued) virtio_kick(&tx);
    return queued;
}

static bool poll(void) {
    if (!device) return false;
    /* Idle: nothing queued, nothing to queue, and no device access. */
    if (state == STOPPED && !audio_ready()) return true;
    if (!reclaim()) return fail();
    if (answer_bytes) {
        int result = answered();
        if (result <= 0) return !result;
        state = state == STARTING ? RUNNING : STOPPED;
    }
    uint64_t now = time_us();
    if (fill()) filled_at = now;
    if (state == STOPPED && held) {
        pcm(R_PCM_START);
        state = STARTING;
    } else if (state == RUNNING && !held && now - filled_at >= STOP_DELAY_US) {
        pcm(R_PCM_STOP);
        state = STOPPING;
    }
    return true;
}

bool board_audio_init(const struct platform_devices *devices, struct audio_device *out) {
    if (!(device = virtio_find(devices, VIRTIO_SOUND, 0))) return false;
    uint32_t streams;
    if (!virtio_start(device, 0, 0) || !virtio_config(device, 4, &streams, sizeof(streams)) ||
        !virtio_queue_init(&control, device, CONTROL, QUEUE_SIZE) ||
        !virtio_queue_init(&tx, device, TX, QUEUE_SIZE) || !virtio_run(device))
        return fail();
    /* The first output stream that plays S16 stereo at 48 kHz. */
    for (stream = 0;; ++stream) {
        if (stream == streams || stream == STREAM_LIMIT) return fail();
        request.info.code = R_PCM_INFO;
        request.info.start = stream;
        request.info.count = 1;
        request.info.size = sizeof(reply) - sizeof(reply.code);
        ask(sizeof(request.info), sizeof(reply));
        if (!finished()) return false;
        if (reply.direction == OUTPUT && (reply.formats[0] & (1u << FORMAT_S16)) &&
            (reply.rates[0] & (1u << RATE_48000)) && reply.channels_min <= USER_AUDIO_CHANNELS &&
            reply.channels_max >= USER_AUDIO_CHANNELS)
            break;
    }
    memset(&request, 0, sizeof(request));
    request.params.code = R_PCM_SET_PARAMS;
    request.params.stream = stream;
    request.params.buffer_bytes = PERIODS * PERIOD_BYTES;
    request.params.period_bytes = PERIOD_BYTES;
    request.params.channels = USER_AUDIO_CHANNELS;
    request.params.format = FORMAT_S16;
    request.params.rate = RATE_48000;
    ask(sizeof(request.params), sizeof(reply.code));
    if (!finished()) return false;
    pcm(R_PCM_PREPARE);
    if (!finished()) return false;
    for (unsigned i = 0; i < PERIODS; ++i) periods[i].stream = stream;
    *out = (struct audio_device){.poll = poll, .latency = latency};
    return true;
}
