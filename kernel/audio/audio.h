#ifndef SOS2_AUDIO_H
#define SOS2_AUDIO_H
#include "boot/devices.h"
#include "memory/vm.h"

/* Audio output, the SYS_AUDIO_* calls (sdk/include/user_abi.h): a process opens
 * streams, each a queue of about half a second of frames, and the mixer sums
 * the playing streams for the output device. Without a device the streams
 * still play, silently, at USER_AUDIO_RATE. All of it runs on CPU 0. */
void audio_init(const struct platform_devices *);
/* From the main loop: feeds the device, or plays the streams silently, as
 * far as real time has gone. */
void audio_poll(void);
/* number: SYS_AUDIO_OPEN (handle: 1 or 0, held or playing), or of the stream
 * handle: WRITE (argument: the frames, count of them), CONTROL (argument:
 * USER_AUDIO_*, count: value), STATUS (argument: a struct user_audio_status;
 * handle 0 for the device's figures) or CLOSE. */
int32_t audio_call(unsigned pid, const struct vm_space *, unsigned number, uint32_t handle,
                   user_ptr argument, uint32_t count);
/* A process stopped: its streams close, and the frames they still queued are
 * dropped. */
void audio_close_process(unsigned pid);
/* Whether one of a process's streams holds frames to play, neither paused
 * nor at volume 0. */
bool audio_process_playing(unsigned pid);

/* A frame as SYS_AUDIO_WRITE carries it: signed 16-bit samples, left then right. */
struct audio_frame {
    int16_t left, right;
};

/* An output device, which takes the mixer's frames as it has room for them. */
struct audio_device {
    /* Takes back what the device played and queues more; false once the
     * device has failed, which leaves the streams to play silently. */
    bool (*poll)(void);
    /* Frames the device holds, still to be heard. */
    uint32_t (*latency)(void);
    /* Slow work of the device's (the Nexus 5's audio DSP firmware, read
     * from the eMMC), a step at a time on the service worker while pending
     * says so; NULL where there is none. */
    bool (*pending)(void);
    void (*service)(void);
    /* True when the output has switched to headphones, if supported. */
    bool (*headphones)(void);
};

/* An output whose DMA plays a ring of frames round and round: a word each,
 * left in the low half, uncached or in the device's own memory
 * (kernel/audio/ring.c keeps them ahead of it). The device powers up for the
 * first audio and down after three seconds without any. */
struct audio_ring {
    uint32_t *words, frames;
    uint32_t align; /* audio starts and ends at a multiple of so many frames */
    bool mono;
    /* Calls audio_ring_start before the DMA starts; what it brought up is
     * down again when it fails. */
    bool (*power_up)(void);
    void (*power_down)(void);
    /* The frame the DMA reads: none of the ring's while it is elsewhere. */
    uint32_t (*position)(void);
};
void audio_ring_init(const struct audio_ring *, struct audio_device *);
bool audio_ring_poll(void);
/* The ring silent, to be played from its first frame. */
void audio_ring_start(void);
bool audio_ring_on(void);

/* The target's output driver. A missing device leaves the mixer playing silently. */
bool board_audio_init(const struct platform_devices *, struct audio_device *);
/* For the service worker (process.c): the device's slow work. */
bool audio_service_pending(void);
void audio_service(void);
/* For the device's driver: the most frames a playing stream holds, which the
 * mixer could take now; and the mix of the playing streams' next count
 * frames at the volume, silence where one runs short, which counts them
 * played: in mono (each channel the mean of the two) for one loudspeaker. */
uint32_t audio_ready(void);
void audio_mix(struct audio_frame *out, uint32_t count, bool mono);
/* Advance unpaused streams on a silent output without constructing samples. */
void audio_discard(uint64_t frames);

/* The volume of the mix, which the device's buttons and the keyboard's volume
 * keys step: from 0, silent, to AUDIO_VOLUME_STEPS, full scale, 3 dB a step.
 * Speakers and headphones keep separate levels, initially 12 and 7. */
enum { AUDIO_VOLUME_STEPS = 15 };
bool audio_headphones(void);
unsigned audio_volume(void);
void audio_volume_step(int step);
#endif
