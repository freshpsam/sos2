#include "config.h"
#include "AudioQueueSOS2.h"

#include <atomic>
#include <utility>
#include <wtf/Seconds.h>
#include <wtf/StdLibExtras.h>

namespace WebCore {

// Less than a stream takes, so that a new one has room for all of the queue.
constexpr uint32_t capacity = USER_AUDIO_RATE / 2;

constexpr Seconds openInterval = 100_ms;

// Whether a queue that can be heard got no stream.
static std::atomic<bool> streamWanted;

user_audio_status AudioQueueSOS2::status()
{
    user_audio_status status { };
    sos2_audio_status(m_stream, &status);
    auto now = MonotonicTime::now();
    uint32_t played = 0;
    if (m_stream)
        played = std::min<uint64_t>(status.played - std::exchange(m_streamPlayed, status.played), m_queued);
    else if (m_playing) {
        played = std::min<double>((now - m_playedUntil).seconds() * USER_AUDIO_RATE, m_queued);
        // An empty queue does not make up for the time that it waited.
        m_playedUntil = played == m_queued ? now : m_playedUntil + Seconds(static_cast<double>(played) / USER_AUDIO_RATE);
    }
    m_head = (m_head + played) % capacity;
    m_queued -= played;
    m_played += played;
    // Without a stream, the device's delay is that of others' sounds, which
    // come and go: the clock runs on with the delay that it had.
    if (m_stream || !m_playing)
        m_latency = status.latency;
    if (now >= m_nextOpen)
        updateStream();
    status.played = m_played;
    status.queued = m_queued;
    status.capacity = capacity;
    status.latency = m_latency;
    return status;
}

uint32_t AudioQueueSOS2::write(const int16_t* samples, size_t frames)
{
    status();
    uint32_t count = std::min<size_t>(frames, capacity - m_queued);
    if (m_samples.isEmpty())
        m_samples.grow(capacity * USER_AUDIO_CHANNELS);
    // In at most two pieces, around the ring's end.
    for (uint32_t left = count; left;) {
        uint32_t position = (m_head + m_queued) % capacity;
        uint32_t piece = std::min(left, capacity - position);
        auto target = m_samples.mutableSpan().subspan(position * USER_AUDIO_CHANNELS, piece * USER_AUDIO_CHANNELS);
        if (samples) {
            memcpySpan(target, unsafeMakeSpan(samples, target.size()));
            samples += target.size();
        } else
            zeroSpan(target);
        m_queued += piece;
        send(position, piece);
        left -= piece;
    }
    return count;
}

void AudioQueueSOS2::flush()
{
    status();
    if (m_stream)
        sos2_audio_flush(m_stream);
    m_samples.clear();
    m_head = 0;
    m_queued = 0;
}

void AudioQueueSOS2::setPlaying(bool playing)
{
    status();
    if (std::exchange(m_playing, playing) == playing)
        return;
    m_playedUntil = MonotonicTime::now();
    if (playing)
        openStream();
    else
        closeStream();
}

void AudioQueueSOS2::setVolume(unsigned volume)
{
    status();
    m_volume = volume;
    if (m_stream)
        sos2_audio_volume(m_stream, volume);
    updateStream();
}

void AudioQueueSOS2::updateStream()
{
    if (m_stream && !m_volume && streamWanted.exchange(false))
        closeStream();
    else if (!m_stream && m_volume && m_playing)
        openStream();
}

void AudioQueueSOS2::openStream()
{
    m_stream = std::max(sos2_audio_open(0), 0);
    if (m_volume)
        streamWanted = !m_stream;
    if (!m_stream) {
        m_nextOpen = MonotonicTime::now() + openInterval;
        return;
    }
    m_streamPlayed = 0;
    sos2_audio_volume(m_stream, m_volume);
    uint32_t first = std::min(m_queued, capacity - m_head);
    send(m_head, first);
    send(0, m_queued - first);
}

void AudioQueueSOS2::closeStream()
{
    if (!m_stream)
        return;
    sos2_audio_close(std::exchange(m_stream, 0));
    m_playedUntil = MonotonicTime::now();
}

void AudioQueueSOS2::send(uint32_t position, uint32_t frames)
{
    if (!m_stream || !frames)
        return;
    auto samples = m_samples.span().subspan(position * USER_AUDIO_CHANNELS, frames * USER_AUDIO_CHANNELS);
    if (sos2_audio_write(m_stream, samples.data(), frames) == static_cast<int>(frames))
        return;
    closeStream();
    m_nextOpen = MonotonicTime::now() + openInterval;
}

} // namespace WebCore
