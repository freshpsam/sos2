#pragma once

#include <sos2.h>
#include <wtf/MonotonicTime.h>
#include <wtf/Vector.h>

namespace WebCore {

// What a renderer's sound plays through: a queue of half a second that takes,
// plays and reports frames as an audio stream of the system does
// (sos2_audio_open). The system has 32 streams and a page eight, so the queue
// has one only while it plays. Without one it plays at the same rate, unheard,
// and tries again if it could be heard. Muted, it leaves its own to a queue
// that got none, but not before: the clock would not run evenly through the
// change. The renderer's lock guards it.
class AudioQueueSOS2 {
public:
    ~AudioQueueSOS2() { closeStream(); }

    // The queue's own frames, and the device's figures.
    user_audio_status status();
    // Queues frames, or silence without samples, and returns how many it took.
    uint32_t write(const int16_t* samples, size_t frames);
    void flush();
    void setPlaying(bool);
    void setVolume(unsigned); // up to USER_AUDIO_VOLUME_MAX

private:
    void updateStream();
    void openStream();
    void closeStream();
    void send(uint32_t position, uint32_t frames);

    Vector<int16_t> m_samples; // a ring, none while nothing was written
    uint32_t m_head { 0 }; // the next frame to play
    uint32_t m_queued { 0 };
    uint64_t m_played { 0 };
    bool m_playing { false };
    unsigned m_volume { USER_AUDIO_VOLUME_MAX };
    int m_stream { 0 }; // it has all that is queued
    uint64_t m_streamPlayed { 0 }; // of it, counted in m_played
    uint32_t m_latency { 0 }; // the device's, or what it last was for a stream
    MonotonicTime m_playedUntil; // without a stream
    MonotonicTime m_nextOpen; // after a refusal
};

} // namespace WebCore
