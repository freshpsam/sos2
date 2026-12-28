#include "config.h"
#include "AudioDestinationResampler.h"

#include "AudioArray.h"
#include "AudioBus.h"
#include "AudioUtilities.h"
#include "ThreadBudgetSOS2.h"
#include <array>
#include <sos2.h>
#include <wtf/Condition.h>
#include <wtf/Lock.h>
#include <wtf/ThreadSafeRefCounted.h>
#include <wtf/Threading.h>

namespace WebCore {

namespace {

// Frames rendered at a time: four render quanta, about 11 ms.
constexpr size_t sliceFrames = 4 * AudioUtilities::renderQuantumSize;
// Frames kept waiting to play, about 64 ms: the page's other threads can
// hold the render thread up that long before the sound breaks.
constexpr size_t queueFrames = 6 * sliceFrames;
// Silence after which the stream is closed.
constexpr size_t idleFrames = 2 * USER_AUDIO_RATE;

int16_t toSample(float value)
{
    // NaN, which a graph can make, is silence.
    if (!(value > -1))
        return value <= -1 ? -32767 : 0;
    return static_cast<int16_t>(std::min(value, 1.0f) * 32767);
}

// Queues frames of silence on a stream, as many as it takes.
void writeSilence(int stream, size_t frames)
{
    constexpr size_t chunkFrames = 4096;
    // Not const: zeros in .bss take no room in the program file.
    static int16_t silence[chunkFrames * USER_AUDIO_CHANNELS];
    while (frames) {
        int taken = sos2_audio_write(stream, silence, std::min(frames, chunkFrames));
        if (taken <= 0)
            return;
        frames -= taken;
    }
}

} // namespace

// Renders on a thread of its own, keeping an SOS2 audio stream of its own a
// little ahead of the device. The stream is open only while the context is
// heard, so that a silent one leaves the device idle and its page among the
// silent ones (which the kernel parks first); without it a clock of the
// destination's own keeps the same pace, so time still runs.
class AudioDestinationSOS2 final : public AudioDestinationResampler, public ThreadSafeRefCounted<AudioDestinationSOS2, WTF::DestructionThread::Main> {
public:
    explicit AudioDestinationSOS2(const CreationOptions&);
    ~AudioDestinationSOS2();

    void ref() const final { ThreadSafeRefCounted::ref(); }
    void deref() const final { ThreadSafeRefCounted::deref(); }

private:
    void startRendering(CompletionHandler<void(bool)>&&) final;
    void stopRendering(CompletionHandler<void(bool)>&&) final;
    MediaTime outputLatency() const final;

    void run();
    bool renderSlice(Seconds position, MonotonicTime) WTF_REQUIRES_LOCK(m_lock);
    void closeStream(size_t queued) WTF_REQUIRES_LOCK(m_lock);

    // The channels the rendered sound comes out in, a slice each.
    AudioFloatArray m_channels;
    std::optional<MediaThreadsSOS2> m_threads; // m_thread's
    RefPtr<Thread> m_thread;
    Lock m_lock;
    Condition m_wake;
    bool m_rendering WTF_GUARDED_BY_LOCK(m_lock) { false };
    bool m_quitting WTF_GUARDED_BY_LOCK(m_lock) { false };
    int m_stream WTF_GUARDED_BY_LOCK(m_lock) { 0 }; // sos2_audio_open's, 0 without one
    MonotonicTime m_nextOpen WTF_GUARDED_BY_LOCK(m_lock); // when to try again after a failed open
    // Frames the destination's own clock has yet to play.
    double m_clockQueued WTF_GUARDED_BY_LOCK(m_lock) { 0 };
    uint64_t m_sentFrames WTF_GUARDED_BY_LOCK(m_lock) { 0 };
    size_t m_silentFrames WTF_GUARDED_BY_LOCK(m_lock) { 0 };
    std::array<int16_t, sliceFrames * USER_AUDIO_CHANNELS> m_samples WTF_GUARDED_BY_LOCK(m_lock);
    std::atomic<uint32_t> m_latencyFrames { 0 };
};

AudioDestinationSOS2::AudioDestinationSOS2(const CreationOptions& options)
    : AudioDestinationResampler(options, hardwareSampleRate())
    , m_channels(sliceFrames * options.numberOfOutputChannels)
{
    for (unsigned i = 0; i < options.numberOfOutputChannels; ++i)
        m_outputBus->setChannelMemory(i, m_channels.span().subspan(i * sliceFrames, sliceFrames));
}

AudioDestinationSOS2::~AudioDestinationSOS2()
{
    {
        Locker locker { m_lock };
        m_quitting = true;
        m_wake.notifyOne();
    }
    if (m_thread)
        m_thread->waitForCompletion();
}

void AudioDestinationSOS2::startRendering(CompletionHandler<void(bool)>&& completionHandler)
{
    if (!m_threads && !(m_threads = MediaThreadsSOS2::take(1))) {
        completionHandler(false);
        return;
    }
    setIsPlaying(true);
    {
        Locker locker { m_lock };
        m_rendering = true;
        m_wake.notifyOne();
    }
    if (!m_thread)
        m_thread = Thread::create("SOS2 Web Audio"_s, [this] { run(); }, ThreadType::Audio, Thread::QOS::UserInteractive);
    completionHandler(true);
}

void AudioDestinationSOS2::stopRendering(CompletionHandler<void(bool)>&& completionHandler)
{
    setIsPlaying(false);
    {
        // Waits for a slice being rendered: once stopped, the context's time
        // stands still.
        Locker locker { m_lock };
        m_rendering = false;
        m_wake.notifyOne();
    }
    completionHandler(true);
}

MediaTime AudioDestinationSOS2::outputLatency() const
{
    return MediaTime(m_latencyFrames.load(), USER_AUDIO_RATE);
}

void AudioDestinationSOS2::run()
{
    Locker locker { m_lock };
    std::optional<MonotonicTime> lastWake;
    while (!m_quitting) {
        if (!m_rendering) {
            closeStream(0);
            lastWake = std::nullopt;
            m_wake.wait(m_lock);
            continue;
        }
        // The own clock goes on from where it stood, not catching up on time
        // the thread was held up or the context stopped.
        auto now = MonotonicTime::now();
        if (lastWake)
            m_clockQueued = std::max(m_clockQueued - (now - *lastWake).seconds() * USER_AUDIO_RATE, 0.0);
        else {
            m_clockQueued = 0;
            m_silentFrames = 0;
        }
        lastWake = now;

        // Stream 0, with none open, gives the device's figures.
        user_audio_status status { };
        sos2_audio_status(m_stream, &status);
        size_t queued = m_stream ? status.queued : static_cast<size_t>(m_clockQueued);
        m_latencyFrames = queued + status.latency;
        // What is heard now: what was sent, less what waits and what the device holds.
        Seconds position { static_cast<double>(m_sentFrames - std::min<uint64_t>(m_sentFrames, queued + status.latency)) / USER_AUDIO_RATE };

        while (queued < queueFrames) {
            bool audible = renderSlice(position, now);
            m_silentFrames = audible ? 0 : std::min(m_silentFrames + sliceFrames, idleFrames);
            if (audible && !m_stream && now >= m_nextOpen) {
                m_stream = std::max(sos2_audio_open(0), 0);
                // What the own clock had yet to play is heard as silence, so
                // that time runs on evenly. With every stream taken, the
                // sound goes unheard for a second before the next try.
                if (m_stream)
                    writeSilence(m_stream, queued);
                else
                    m_nextOpen = now + 1_s;
            }
            if (m_silentFrames >= idleFrames)
                closeStream(queued);
            if (m_stream) {
                size_t sent = 0;
                while (sent < sliceFrames) {
                    int wrote = sos2_audio_write(m_stream, m_samples.data() + sent * USER_AUDIO_CHANNELS, sliceFrames - sent);
                    if (wrote < 0) {
                        closeStream(queued + sent);
                        break;
                    }
                    if (!wrote)
                        break;
                    sent += static_cast<size_t>(wrote);
                }
                if (!m_stream) {
                    m_clockQueued += sliceFrames - sent;
                    queued += sliceFrames;
                } else {
                    queued += sent;
                    if (sent < sliceFrames)
                        break;
                }
            } else {
                m_clockQueued += sliceFrames;
                queued += sliceFrames;
            }
        }
        // Until the queue is a slice short.
        size_t waitFrames = queued + sliceFrames > queueFrames ? queued + sliceFrames - queueFrames : sliceFrames;
        m_wake.waitFor(m_lock, Seconds { static_cast<double>(waitFrames) / USER_AUDIO_RATE });
    }
    closeStream(0);
}

// Pulls a slice of rendered sound, asks for the next, and converts it for the
// stream; true if any of it can be heard.
bool AudioDestinationSOS2::renderSlice(Seconds position, MonotonicTime now)
{
    size_t framesToRender = pullRendered(sliceFrames);
    render(position.seconds(), now, framesToRender);
    m_sentFrames += sliceFrames;

    auto channels = m_channels.span();
    auto left = channels.first(sliceFrames);
    // A mono destination plays on both sides.
    auto right = numberOfOutputChannels() > 1 ? channels.subspan(sliceFrames, sliceFrames) : left;
    bool audible = false;
    for (size_t i = 0; i < sliceFrames; ++i) {
        m_samples[2 * i] = toSample(left[i]);
        m_samples[2 * i + 1] = toSample(right[i]);
        audible |= m_samples[2 * i] || m_samples[2 * i + 1];
    }
    return audible;
}

void AudioDestinationSOS2::closeStream(size_t queued)
{
    if (!m_stream)
        return;
    sos2_audio_close(std::exchange(m_stream, 0));
    // The own clock takes over what the stream had waiting.
    m_clockQueued = queued;
}

Ref<AudioDestination> AudioDestination::create(const CreationOptions& options)
{
    return adoptRef(*new AudioDestinationSOS2(options));
}

float AudioDestination::hardwareSampleRate()
{
    return USER_AUDIO_RATE;
}

unsigned long AudioDestination::maxChannelCount()
{
    return USER_AUDIO_CHANNELS;
}

} // namespace WebCore
