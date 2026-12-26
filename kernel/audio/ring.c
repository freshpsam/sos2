#include "audio.h"
#include "platform.h"

/* The frames a DMA plays round and round (audio.h's struct audio_ring),
 * polled: audio is written from 5 ms ahead of it, and silence a lap ahead
 * behind the audio, so that a poll up to a lap late lets the output fall
 * silent rather than replay old samples; the laps a later one missed are
 * counted from the time that passed. The DMA has stopped when it has not
 * moved for half a second. */
enum { GUARD = 256, STALL_US = 500000, IDLE_US = 3000000, MIX_FRAMES = 512 };

static const struct audio_ring *ring;
static bool on;
/* Frame counts since power-up: played by the DMA, as its position moved;
 * audio written; and the ring written up to, audio or silence. read_at is
 * the DMA's position in the ring at the last poll. */
static uint64_t played, played_at_move, written, cleared;
static uint32_t read_at;
static uint64_t moved_at, heard_at, polled_at;

/* Frames, or silence without them. */
static void put(uint64_t at, const struct audio_frame *frames, uint32_t count) {
    const uint32_t size = ring->frames;
    uint32_t *words = ring->words;
    for (uint32_t i = 0, index = (uint32_t)(at % size); i < count; ++i) {
        uint32_t word =
            frames ? (uint16_t)frames[i].left | (uint32_t)(uint16_t)frames[i].right << 16 : 0;
        mmio_write32((uintptr_t)&words[index], word);
        if (++index == size) index = 0;
    }
}

static void silence(uint64_t end) {
    if (cleared < played) cleared = played;
    if (cleared >= end) return;
    put(cleared, 0, (uint32_t)(end - cleared));
    cleared = end;
}

static void mix(uint64_t at, uint32_t count) {
    /* Cached: each frame passes through it three times. */
    static struct audio_frame frames[MIX_FRAMES] CPU_PRIVATE;
    for (uint32_t n; count; at += n, count -= n) {
        n = count < MIX_FRAMES ? count : MIX_FRAMES;
        audio_mix(frames, n, ring->mono);
        put(at, frames, n);
    }
}

void audio_ring_start(void) {
    put(0, 0, ring->frames);
    barrier();
    played = played_at_move = written = 0;
    cleared = ring->frames;
    read_at = 0;
    moved_at = heard_at = polled_at = time_us();
}

bool audio_ring_on(void) { return on; }

static uint32_t latency(void) { return on && written > played ? (uint32_t)(written - played) : 0; }

static void power_down(void) {
    ring->power_down();
    on = false;
}

bool audio_ring_poll(void) {
    uint32_t ready = audio_ready();
    if (!on) {
        if (!ready) return true;
        if (!ring->power_up()) return false;
        on = true;
    }
    const uint32_t size = ring->frames, align = ring->align;
    uint64_t now = time_us(), due = (now - moved_at) * USER_AUDIO_RATE / 1000000;
    uint32_t at = ring->position();
    /* After a lap or more without a poll, the DMA may stand where it stood,
     * whole laps on: only polls closer than a lap tell a stop. */
    bool lapped = (now - polled_at) * USER_AUDIO_RATE / 1000000 >= size;
    polled_at = now;
    if (at < size && at != read_at) {
        /* The position gives the DMA's progress modulo the ring: the laps
         * of a poll later than one are those the time since implies. */
        uint64_t moved = (at + size - read_at) % size;
        if (due > moved + size / 2) moved += (due - moved + size / 2) / size * size;
        played = played_at_move += moved;
        read_at = at;
        moved_at = now;
    } else if (now - moved_at >= STALL_US) {
        power_down();
        return false;
    } else if (at < size && lapped) {
        /* moved_at stays: a DMA that really stopped is still found out. */
        played = played_at_move + (due + size / 2) / size * size;
    }
    /* Audio from where the last ended, or past the DMA if it ran out. */
    if (ready) {
        uint64_t start = written > played + GUARD ? written : played + GUARD,
                 end = played + size - 2 * GUARD;
        start = (start + align - 1) & ~(uint64_t)(align - 1);
        /* After a poll nearly a lap late, frames between the last silence
         * and start still hold the lap before: silence them first. */
        silence(start);
        if (start < end) {
            uint32_t room = (uint32_t)(end - start) & ~(align - 1);
            uint32_t n = (ready + align - 1) & ~(align - 1);
            if (n > room) n = room;
            mix(start, n);
            written = start + n;
        }
    }
    if (written > played) heard_at = now;
    if (cleared < written) cleared = written;
    silence(played + size);
    barrier(); /* the DMA reads what was written */
    if (!ready && written <= played && now - heard_at >= IDLE_US) power_down();
    return true;
}

void audio_ring_init(const struct audio_ring *output, struct audio_device *out) {
    ring = output;
    *out = (struct audio_device){.poll = audio_ring_poll, .latency = latency};
}
