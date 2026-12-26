#include "audio.h"
#include "platform.h"
#include "desktop/page_host.h"
/* A fixed table of streams, each with its queue in cached kernel pages from
 * the pool, taken at its open and returned at its close or when the process
 * stops; a stream's handle is its place in the table, from 1. A web page
 * opens one for each media element that plays and each Web Audio context
 * that is heard. Frames leave a queue as the device takes them, or, without
 * one, as real time passes: either way played counts them. Syscalls and the
 * main loop both run on CPU 0, so nothing here needs a lock. */
enum {
    STREAMS = 32,
    QUEUE_PAGES = 24,
    CAPACITY = QUEUE_PAGES * PAGE_SIZE / sizeof(struct audio_frame), /* 0.51 s */
    MIX_CHUNK = 128
};

_Static_assert(sizeof(struct audio_frame) == 2 * USER_AUDIO_CHANNELS, "audio frame layout");
_Static_assert(USER_AUDIO_RATE % 1000 == 0, "the silent clock counts frames per millisecond");
_Static_assert(USER_AUDIO_VOLUME_MAX == 1u << 15, "the mixer scales by Q15 gains");

struct stream {
    struct audio_frame *queue; /* NULL: free */
    unsigned pid;
    uint32_t head, count; /* the next frame to play, and how many wait */
    uint64_t played;
    uint32_t gain; /* USER_AUDIO_VOLUME's, Q15 */
    bool paused;
};

static struct stream streams[STREAMS];
static struct audio_device device;
static bool online;
/* Real time in frames at the last poll: the silent clock. */
static uint64_t clock_frames;

/* The process's stream of that handle, or NULL. */
static struct stream *stream_of(unsigned pid, uint32_t handle) {
    struct stream *s = handle && handle <= STREAMS ? &streams[handle - 1] : 0;
    return s && s->queue && s->pid == pid ? s : 0;
}

static void consume(struct stream *s, uint32_t count) {
    s->head = (s->head + count) % CAPACITY;
    s->count -= count;
    s->played += count;
}

static void close_stream(struct stream *s) {
    vm_cpu_free(s->queue, QUEUE_PAGES);
    *s = (struct stream){0};
}

void audio_init(const struct platform_devices *devices) {
    online = board_audio_init(devices, &device);
}

/* Each call runs this first too: STATUS then reports the present, and frames
 * written to an empty stream are not played for time that passed before they
 * came. The present is the main loop's turn (loop_time_us), in which calls
 * run as well, so every reading of the silent clock comes from one source. */
void audio_poll(void) {
    uint64_t now = loop_time_us() * (USER_AUDIO_RATE / 1000) / 1000, due = now - clock_frames;
    clock_frames = now;
    if (online) {
        online = device.poll();
        return;
    }
    audio_discard(due);
}

void audio_discard(uint64_t due) {
    for (unsigned i = 0; i < STREAMS; ++i) {
        struct stream *s = &streams[i];
        if (s->queue && !s->paused) consume(s, s->count < due ? s->count : (uint32_t)due);
    }
}

bool audio_service_pending(void) { return online && device.pending && device.pending(); }

void audio_service(void) {
    if (online && device.service) device.service();
}

uint32_t audio_ready(void) {
    uint32_t most = 0;
    for (unsigned i = 0; i < STREAMS; ++i)
        if (streams[i].queue && !streams[i].paused && streams[i].count > most)
            most = streams[i].count;
    return most;
}

static int16_t clip(int32_t sample) {
    return sample > INT16_MAX ? INT16_MAX : sample < INT16_MIN ? INT16_MIN : (int16_t)sample;
}

/* Sums in 32 bits, a chunk at a time, each stream at its gain, and
 * saturates only the total. */
static void mix(struct audio_frame *out, uint32_t count) {
    while (count) {
        int32_t sum[2 * MIX_CHUNK] = {0};
        uint32_t n = count < MIX_CHUNK ? count : MIX_CHUNK;
        for (unsigned i = 0; i < STREAMS; ++i) {
            struct stream *s = &streams[i];
            if (!s->queue || s->paused) continue;
            uint32_t take = s->count < n ? s->count : n;
            int32_t gain = (int32_t)s->gain;
            for (uint32_t k = 0, at = s->head; k < take; ++k) {
                sum[2 * k] += s->queue[at].left * gain >> 15;
                sum[2 * k + 1] += s->queue[at].right * gain >> 15;
                if (++at == CAPACITY) at = 0;
            }
            consume(s, take);
        }
        for (uint32_t k = 0; k < n; ++k)
            out[k] = (struct audio_frame){clip(sum[2 * k]), clip(sum[2 * k + 1])};
        out += n;
        count -= n;
    }
}

static unsigned volume[2] = {12, 7};

bool audio_headphones(void) { return device.headphones && device.headphones(); }

unsigned audio_volume(void) { return volume[audio_headphones()]; }

void audio_volume_step(int step) {
    unsigned *level = &volume[audio_headphones()];
    if (step > 0 && *level < AUDIO_VOLUME_STEPS) ++*level;
    if (step < 0 && *level) --*level;
}

/* Q15 gains of the volume's steps. */
static const uint16_t volume_gain[AUDIO_VOLUME_STEPS + 1] = {
    0, 260, 368, 519, 734, 1036, 1464, 2068, 2920, 4125, 5827, 8231, 11627, 16423, 23198, 32768};

void audio_mix(struct audio_frame *out, uint32_t count, bool mono) {
    mix(out, count);
    int32_t gain = volume_gain[audio_volume()];
    if (gain == volume_gain[AUDIO_VOLUME_STEPS] && !mono) return;
    for (uint32_t i = 0; i < count; ++i) {
        int32_t left = out[i].left, right = out[i].right;
        if (mono) left = right = (left + right) >> 1;
        out[i] = (struct audio_frame){(int16_t)(left * gain >> 15), (int16_t)(right * gain >> 15)};
    }
}

/* Takes as many frames as fit, in at most two pieces around the queue's end. */
static int32_t write_frames(struct stream *s, const struct vm_space *space, user_ptr from,
                            uint32_t count) {
    const size_t frame = sizeof(struct audio_frame);
    uint32_t n = CAPACITY - s->count, tail = (s->head + s->count) % CAPACITY;
    if (n > count) n = count;
    uint32_t first = CAPACITY - tail < n ? CAPACITY - tail : n;
    if (!vm_copy_from_user(space, s->queue + tail, from, first * frame) ||
        !vm_copy_from_user(space, s->queue, from + first * frame, (n - first) * frame))
        return USER_EFAULT;
    s->count += n;
    return (int32_t)n;
}

static int32_t open_stream(unsigned pid, uint32_t paused) {
    enum { PROCESS_STREAMS = 8 };
    if (paused > 1) return USER_EINVAL;
    unsigned owned = 0;
    for (unsigned i = 0; i < STREAMS; ++i)
        if (streams[i].queue && streams[i].pid == pid) ++owned;
    if (owned >= PROCESS_STREAMS) return USER_EAGAIN;
    for (unsigned i = 0; i < STREAMS; ++i) {
        if (streams[i].queue) continue;
        struct audio_frame *queue = vm_cpu_alloc(QUEUE_PAGES);
        if (!queue) return USER_ENOMEM;
        streams[i] = (struct stream){
            .queue = queue, .pid = pid, .gain = USER_AUDIO_VOLUME_MAX, .paused = paused};
        return (int32_t)i + 1;
    }
    return USER_EAGAIN;
}

int32_t audio_call(unsigned pid, const struct vm_space *space, unsigned number, uint32_t handle,
                   user_ptr argument, uint32_t count) {
    audio_poll();
    if (number == SYS_AUDIO_OPEN) return open_stream(pid, handle);
    struct stream *s = stream_of(pid, handle);
    if (!s && (handle || number != SYS_AUDIO_STATUS)) return USER_EBADF;
    switch (number) {
        case SYS_AUDIO_WRITE: return write_frames(s, space, argument, count);
        case SYS_AUDIO_CONTROL:
            switch ((uint32_t)argument) {
                case USER_AUDIO_PAUSE:
                    if (count > 1) return USER_EINVAL;
                    s->paused = count;
                    return 0;
                case USER_AUDIO_FLUSH:
                    if (count) return USER_EINVAL;
                    s->head = s->count = 0;
                    return 0;
                case USER_AUDIO_VOLUME:
                    if (count > USER_AUDIO_VOLUME_MAX) return USER_EINVAL;
                    s->gain = count;
                    return 0;
                default: return USER_EINVAL;
            }
        case SYS_AUDIO_CLOSE: close_stream(s); return 0;
        default: {
            struct user_audio_status status = {.played = s ? s->played : 0,
                                               .queued = s ? s->count : 0,
                                               .capacity = CAPACITY,
                                               .latency = online ? device.latency() : 0,
                                               .flags = online ? USER_AUDIO_DEVICE : 0,
                                               .display_us = page_host_display_latency_us()};
            return vm_copy_to_user(space, argument, &status, sizeof(status)) ? 0 : USER_EFAULT;
        }
    }
}

void audio_close_process(unsigned pid) {
    for (unsigned i = 0; i < STREAMS; ++i)
        if (streams[i].queue && streams[i].pid == pid) close_stream(&streams[i]);
}

bool audio_process_playing(unsigned pid) {
    for (unsigned i = 0; i < STREAMS; ++i) {
        const struct stream *s = &streams[i];
        if (s->queue && s->pid == pid && !s->paused && s->gain && s->count) return true;
    }
    return false;
}
