#include "audio/audio.h"
#include "nexus5.h"
#include "platform.h"
#include "process/process.h"

/* The Nexus 5's loudspeaker, played as the stock system plays it: PCM
 * through the audio DSP (adsp.c, q6audio.c) to the WCD9320 codec over
 * SLIMbus (slimbus.c, wcd9320.c), whose own class-D driver feeds the
 * speaker (the mixer path "speaker": SLIM RX1 into RX7, its compander, the
 * speaker driver).
 *
 * The DSP's firmware loads once, when the first app or page opens, a step
 * at a time (its 9 MB come from Android's system partition); its links come
 * up from the main loop. Until then, and while sound is off, the streams
 * play silently in real time, as without a device. When a stream has frames
 * the path powers up: the bus, the codec's speaker route, the DSP's port,
 * route and stream; then 20 ms periods of the mix (mono, at the volume the
 * keys set) go to the DSP from a ring in uncached RAM, each written again
 * once the DSP has read it, with silence where the streams run short; the
 * DSP holds 240 ms of them. Three seconds after the last frame it all powers
 * down again. A failure powers down what came up and tries again 10 s
 * later; after three without a period read between them, the streams play
 * silently until a restart. */
enum {
    PERIOD = 960, /* frames: 20 ms */
    PERIODS = 16, /* the ring: 320 ms */
    QUEUED = 12,  /* periods the DSP holds at once: 240 ms */
    PERIOD_BYTES = PERIOD * 2,
    RING_BYTES = PERIODS * PERIOD_BYTES,
    MAP_BYTES = PAGES(RING_BYTES) * PAGE_SIZE,
    PIPELINE = PERIOD, /* the DSP's own delay after it has read a period */
    IDLE_US = 3000000,
    LINK_US = 10000000,
    STALL_US = 500000,
    RETRY_US = 10000000,
    ATTEMPTS = 3
};

/* Uncached and at its physical address, as the DSP reads it. */
static int16_t ring[MAP_BYTES / 2] __attribute__((aligned(4096)));

static enum { DORMANT, LOADING, LINKING, IDLE, PLAYING, FAILED } state;

static unsigned failures;
/* silent_at: when the streams last began to pass unheard, and silent_frames
 * the frames they have passed since. */
static uint64_t linking_since, silent_at, silent_frames, heard_at, done_at, retry_at;
/* Periods written to the DSP and periods it has read, counted from the
 * stream's start; the next period's slot is written % PERIODS. */
static uint64_t written, done;
/* The period after the last one written with the streams' frames, and when
 * the DSP had read it: the silence it holds beyond is no stream's latency. */
static uint64_t audible_end, audible_read_at;

/* The streams' frames as real time passes, unheard: counted from
 * silent_at, so that no rounding gathers (a frame lasts 20.83 us). */
static void pass_silently(void) {
    uint64_t frames = (time_us() - silent_at) * USER_AUDIO_RATE / 1000000,
             due = frames - silent_frames;
    if (!due) return;
    silent_frames = frames;
    audio_discard(due);
}

static bool pending(void) { return state == LOADING; }

/* The firmware's steps, on the service worker. */
static void service(void) {
    enum nexus5_adsp_state adsp = nexus5_adsp_load_step();
    if (adsp == NEXUS5_ADSP_FAILED) state = FAILED;
    if (adsp != NEXUS5_ADSP_STARTED) return;
    state = LINKING;
    linking_since = time_us();
}

/* The DSP's APR channel open and its SLIMbus service listed. */
static bool linked(void) {
    bool services = nexus5_q6_poll();
    return nexus5_slimbus_poll() && services;
}

/* One period of the mix, mono at the volume, into its slot. */
static void fill(uint64_t period) {
    static struct audio_frame frames[PERIOD] CPU_PRIVATE;
    int16_t *slot = ring + (period % PERIODS) * PERIOD;
    if (!audio_ready()) {
        memset(slot, 0, PERIOD_BYTES);
        return;
    }
    heard_at = time_us();
    audible_end = period + 1;
    audio_mix(frames, PERIOD, true);
    for (unsigned i = 0; i < PERIOD; ++i) slot[i] = frames[i].left;
}

void nexus5_audio_period_done(void) {
    if (done == written) return;
    failures = 0;
    ++done;
    done_at = time_us();
    if (done == audible_end) audible_read_at = done_at;
}

/* Periods for the DSP up to what it holds. One written to a DSP that had
 * run dry restarts the stall watch: nothing was due from it meanwhile. */
static bool queue(void) {
    while (written - done < QUEUED) {
        if (written == done) done_at = time_us();
        fill(written);
        barrier();
        uint32_t at = (uint32_t)(uintptr_t)ring + (uint32_t)(written % PERIODS) * PERIOD_BYTES;
        if (!nexus5_q6_write(at, PERIOD_BYTES, (uint32_t)written)) return false;
        ++written;
    }
    return true;
}

static void power_down(void) {
    nexus5_q6_close();
    nexus5_speaker_off();
    state = IDLE;
    silent_at = time_us();
    silent_frames = 0;
}

/* What came up powered down again; another try later, unless this was the
 * last. */
static bool fail(void) {
    power_down();
    retry_at = time_us() + RETRY_US;
    if (++failures < ATTEMPTS) return true;
    state = FAILED;
    return false;
}

static bool power_up(void) {
    if (!nexus5_speaker_on()) return fail();
    written = done = audible_end = 0;
    if (!nexus5_q6_map((uint32_t)(uintptr_t)ring, MAP_BYTES) || !nexus5_q6_open()) return fail();
    heard_at = done_at = time_us();
    if (!queue() || !nexus5_q6_run()) return fail();
    state = PLAYING;
    return true;
}

/* Up to the last period with the streams' frames: after a stream ran dry
 * the clock that follows it would otherwise wait for the silence too, until
 * the path powers down three seconds later. */
static uint32_t latency(void) {
    if (state != PLAYING) return 0;
    uint64_t now = time_us(), held, into;
    if (done < audible_end) {
        held = (audible_end - done) * PERIOD + PIPELINE;
        /* The period the DSP reads now, as far as time has gone into it. */
        into = (now - done_at) * USER_AUDIO_RATE / 1000000;
        if (into > PERIOD) into = PERIOD;
    } else {
        /* The DSP has read them all: the last play out through its pipeline. */
        held = PIPELINE;
        into = (now - audible_read_at) * USER_AUDIO_RATE / 1000000;
    }
    return (uint32_t)(held > into ? held - into : 0);
}

static bool poll(void) {
    switch (state) {
        case FAILED: return false;
        case DORMANT:
            if (process_active()) {
                silent_at = time_us();
                state = LOADING;
            }
            return true;
        case LOADING: pass_silently(); return true;
        case LINKING:
            pass_silently();
            if (linked()) state = IDLE;
            else if (time_us() - linking_since >= LINK_US) state = FAILED;
            return state != FAILED;
        case IDLE:
            (void)linked();
            if (!audio_ready() || time_us() < retry_at) {
                pass_silently();
                return true;
            }
            return power_up();
        case PLAYING:
            if (!nexus5_q6_poll() || !queue() || time_us() - done_at >= STALL_US) return fail();
            if (!audio_ready() && time_us() - heard_at >= IDLE_US) power_down();
            return true;
    }
    return false;
}

bool board_audio_init(const struct platform_devices *, struct audio_device *out) {
    state = DORMANT;
    *out = (struct audio_device){
        .poll = poll, .latency = latency, .pending = pending, .service = service};
    return true;
}
