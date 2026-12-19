#include "config.h"
#include "MediaRendererSOS2.h"

#if ENABLE(MEDIA_SOURCE)

#include "AudioStreamSOS2.h"
#include "MediaSampleSOS2.h"
#include <climits>
#include <sos2.h>
#include <unistd.h>
#include <wtf/CheckedArithmetic.h>
#include <wtf/MainThread.h>
#include <wtf/MathExtras.h>
#include <wtf/Seconds.h>

WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkColorSpace.h>
#include <skia/core/SkImage.h>
#include <skia/core/SkPixmap.h>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/imgutils.h>
#include <libavutil/mem.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END

namespace WebCore {

namespace {

// Decoded frames waiting for the clock, and coded samples waiting for a
// decoder: about three seconds of video and four of AAC. Source buffers
// refill the queues on the main thread, which a page's scripts may hold for
// most of a second (YouTube's on the Nexus 5): shorter ones ran dry, and
// video stopped while sound went on. Samples share the source buffer's bytes.
constexpr size_t maximumFrames = 4;
constexpr size_t videoQueueLimit = 96;
constexpr size_t audioQueueLimit = 192;

int64_t microseconds(const MediaTime& time)
{
    return time.toTimeScale(1000000).timeValue();
}

user_audio_status audioStatus(int stream)
{
    user_audio_status status { };
    sos2_audio_status(stream, &status);
    return status;
}

// Frames of the stream heard so far.
uint64_t heardFrames(const user_audio_status& status)
{
    return status.played > status.latency ? status.played - status.latency : 0;
}

} // namespace

MediaRendererSOS2::~MediaRendererSOS2()
{
    shutdown();
}

Ref<MediaRendererSOS2::Track> MediaRendererSOS2::addTrack(const ISOBMFFParserSOS2::Track& info, const AVCodecParameters* parameters)
{
    Locker locker { m_lock };
    bool video = info.kind == ISOBMFFParserSOS2::Kind::Video;
    bool active = !m_shutDown && (video ? !m_video : !m_audio);
    Ref track = adoptRef(*new Track(*this, info, parameters, active));
    if (m_shutDown) {
        Locker trackLocker { track->m_lock };
        track->m_stopping = true;
        return track;
    }
    if (active && video)
        m_video = track.ptr();
    else if (active) {
        // The clock waits for this track's audio from where it is.
        m_anchorTime = clockTime();
        m_anchorWall.reset();
        m_audio = track.ptr();
        m_audioDrained = false;
        m_audioFinished = false;
        if (!m_audioStream) {
            m_audioStream = std::max(sos2_audio_open(!m_playing), 0);
            applyVolume();
        }
    }
    m_tracks.append(track);
    track->start();
    return track;
}

void MediaRendererSOS2::removeTrack(Track& track)
{
    {
        Locker locker { m_lock };
        if (m_video == &track) {
            m_video = nullptr;
            m_frames.clear();
            m_showFirstFrame = true;
            m_frameTaken.notifyAll();
        } else if (m_audio == &track) {
            followMonotonicTime();
            m_audio = nullptr;
            if (m_audioStream)
                sos2_audio_flush(m_audioStream);
            m_audioAnchored = false;
            m_resumed.notifyAll();
        }
        if (!m_tracks.removeFirstMatching([&](auto& item) { return item.ptr() == &track; }))
            return;
    }
    track.stop();
}

void MediaRendererSOS2::shutdown()
{
    Vector<Ref<Track>> tracks;
    {
        Locker locker { m_lock };
        m_shutDown = true;
        tracks = WTF::move(m_tracks);
        m_audio = nullptr;
        m_video = nullptr;
        m_frames.clear();
        m_frameTaken.notifyAll();
        m_resumed.notifyAll();
    }
    for (auto& track : tracks)
        track->stop();
    Locker locker { m_lock };
    if (int stream = std::exchange(m_audioStream, 0))
        sos2_audio_close(stream);
}

void MediaRendererSOS2::play()
{
    Locker locker { m_lock };
    m_playing = true;
    if (m_audioStream)
        sos2_audio_pause(m_audioStream, 0);
    m_resumed.notifyAll();
}

void MediaRendererSOS2::pause()
{
    Locker locker { m_lock };
    if (m_playing && !followsAudio()) {
        m_anchorTime = clockTime();
        m_anchorWall.reset();
    }
    m_playing = false;
    if (m_audioStream)
        sos2_audio_pause(m_audioStream, 1);
}

void MediaRendererSOS2::seek(const MediaTime& time)
{
    Locker locker { m_lock };
    // Until the source buffers flush the tracks, a decoder thread could still
    // write a sample from before the seek and anchor the clock there.
    for (auto& track : m_tracks) {
        Locker trackLocker { track->m_lock };
        track->invalidate();
    }
    // The sound queued from before the seek goes too: it was heard after the
    // seek, and the clock waited for it (half a second at most) before it
    // started. Source buffers flush their tracks after this as well; a media
    // file's demuxer only seeks.
    if (m_audioStream)
        sos2_audio_flush(m_audioStream);
    m_anchorTime = time;
    m_audioAnchored = false;
    m_audioDrained = false;
    m_audioFinished = false;
    m_anchorWall.reset();
    m_frames.clear();
    m_showFirstFrame = true;
    m_frameTaken.notifyAll();
    m_resumed.notifyAll();
}

MediaTime MediaRendererSOS2::clockTime(uint32_t* displayDelay) const
{
    if (followsAudio()) {
        if (!m_audioAnchored)
            return m_anchorTime;
        auto status = audioStatus(m_audioStream);
        m_heard = std::max(m_heard, heardFrames(status));
        if (displayDelay)
            *displayDelay = status.display_us;
        return m_anchorTime + MediaTime(m_heard > m_anchorPosition ? m_heard - m_anchorPosition : 0, USER_AUDIO_RATE);
    }
    if (!m_anchorWall)
        return m_anchorTime;
    return m_anchorTime + MediaTime::createWithDouble((MonotonicTime::now() - *m_anchorWall).seconds());
}

void MediaRendererSOS2::followMonotonicTime()
{
    m_anchorTime = clockTime();
    m_anchorWall = m_playing ? std::optional { MonotonicTime::now() } : std::nullopt;
}

void MediaRendererSOS2::setVolume(float volume)
{
    Locker locker { m_lock };
    m_volume = volume;
    applyVolume();
}

void MediaRendererSOS2::setMuted(bool muted)
{
    Locker locker { m_lock };
    m_muted = muted;
    applyVolume();
}

void MediaRendererSOS2::applyVolume()
{
    if (m_audioStream)
        sos2_audio_volume(m_audioStream, m_muted ? 0 : static_cast<unsigned>(std::lround(m_volume * USER_AUDIO_VOLUME_MAX)));
}

MediaTime MediaRendererSOS2::currentTime() const
{
    Locker locker { m_lock };
    return clockTime();
}

bool MediaRendererSOS2::timeIsProgressing() const
{
    Locker locker { m_lock };
    return m_playing && (followsAudio() ? m_audioAnchored : !!m_anchorWall);
}

void MediaRendererSOS2::setOutputSize(const IntSize& size)
{
    Locker locker { m_lock };
    m_outputSize = size;
}

FloatSize MediaRendererSOS2::naturalSize() const
{
    Locker locker { m_lock };
    if (!m_decodedSize.isEmpty())
        return m_decodedSize;
    return m_video ? FloatSize(m_video->info().width, m_video->info().height) : FloatSize();
}

RefPtr<NativeImage> MediaRendererSOS2::currentFrame() const
{
    Locker locker { m_lock };
    return m_current;
}

MediaTime MediaRendererSOS2::currentFrameTime() const
{
    Locker locker { m_lock };
    return m_currentTime;
}

unsigned MediaRendererSOS2::shownFrames() const
{
    Locker locker { m_lock };
    return m_shownFrames;
}

unsigned MediaRendererSOS2::droppedFrames() const
{
    Locker locker { m_lock };
    return m_droppedFrames;
}

bool MediaRendererSOS2::hasAudio() const
{
    Locker locker { m_lock };
    return !!m_audio;
}

bool MediaRendererSOS2::hasVideo() const
{
    Locker locker { m_lock };
    return !!m_video;
}

// The size the page paints video at, so that conversion on this decoder
// thread does all the scaling and the page's paint copies frames as they are.
// Sizes over maximumConvertedPixels keep the frame's own: Skia then scales
// what the page shows of it.
IntSize MediaRendererSOS2::frameSize(int width, int height) const
{
    Locker locker { m_lock };
    IntSize box = m_outputSize;
    if (box.isEmpty() || box.unclampedArea() > maximumConvertedPixels)
        return { width, height };
    return box;
}

bool MediaRendererSOS2::advance()
{
    std::optional<Frame> shown;
    {
        Locker locker { m_lock };
        // Audio that ended before the video leaves the rest to monotonic time.
        if (followsAudio() && m_audioDrained) {
            auto status = audioStatus(m_audioStream);
            if (!status.queued && !status.latency) {
                followMonotonicTime();
                m_audioFinished = true;
            }
        }
        // Without audio, the clock starts with the first frame to show, and
        // at once for audio alone with no stream to play it (every one
        // taken): it plays silently, as in other browsers.
        if (m_playing && !m_anchorWall && !followsAudio() && ((m_audio && !m_video) || !m_frames.isEmpty() || m_current))
            m_anchorWall = MonotonicTime::now();
        // A frame shows the display's delay after it is taken: take it that
        // much before its sound is heard.
        uint32_t displayDelay = 0;
        MediaTime now = clockTime(&displayDelay);
        if (displayDelay)
            now = now + MediaTime(displayDelay, 1000000);
        if (m_showFirstFrame && !m_frames.isEmpty()) {
            shown = WTF::move(m_frames[0]);
            m_frames.removeAt(0);
            m_showFirstFrame = false;
        }
        while (m_frames.size() > 1 && m_frames[1].time <= now) {
            m_frames.removeAt(0);
            ++m_droppedFrames;
        }
        if (!m_frames.isEmpty() && m_frames[0].time <= now) {
            if (shown)
                ++m_droppedFrames;
            shown = WTF::move(m_frames[0]);
            m_frames.removeAt(0);
        }
        if (!shown)
            return false;
        m_frameTaken.notifyAll();
        // Under the lock: two threads advancing never show frames out of order.
        m_current = NativeImage::create(WTF::move(shown->image));
        m_currentTime = shown->time;
        m_decodedSize = shown->decodedSize;
        ++m_shownFrames;
    }
    return true;
}

bool MediaRendererSOS2::pushFrame(Track& track, unsigned generation, Frame&& frame)
{
    Locker locker { m_lock };
    while (m_frames.size() >= maximumFrames && m_video == &track && track.current(generation))
        m_frameTaken.wait(m_lock);
    if (m_video != &track || !track.current(generation))
        return false;
    m_frames.append(WTF::move(frame));
    return true;
}

bool MediaRendererSOS2::writeAudio(Track& track, unsigned generation, int64_t time, std::span<const int16_t> pcm)
{
    while (!pcm.empty()) {
        size_t written;
        {
            // Under the lock, so that a flush cannot slip between the
            // generation check and the write.
            Locker locker { m_lock };
            if (!m_audioStream || m_audio != &track || !track.current(generation))
                return false;
            if (!m_audioAnchored) {
                // These frames are heard once those already queued are, and
                // the clock never goes back. Sound that starts after the time
                // the clock waits at (from 18 ms after a seek to 0 in a WebM
                // file whose Opus frames start before 0) follows that much
                // silence, as far as the stream has room, so that the clock
                // starts at that time; beyond that, it moves on to the sound.
                auto status = audioStatus(m_audioStream);
                MediaTime start(time, 1000000);
                int64_t lead = start > m_anchorTime ? (start - m_anchorTime).toTimeScale(USER_AUDIO_RATE).timeValue() : 0;
                if (lead > status.capacity - status.queued)
                    m_anchorTime = start;
                else
                    AudioStreamSOS2::writeSilence(m_audioStream, lead);
                m_anchorPosition = status.played + status.queued;
                m_heard = 0;
                m_audioAnchored = true;
            }
            m_audioDrained = false;
            int result = sos2_audio_write(m_audioStream, pcm.data(), pcm.size() / USER_AUDIO_CHANNELS);
            if (result < 0)
                return false;
            written = static_cast<size_t>(result) * USER_AUDIO_CHANNELS;
        }
        pcm = pcm.subspan(written);
        if (pcm.empty())
            break;
        {
            // A paused stream does not drain: wait for playback. A full stream
            // drains in real time, interruptibly on flush, seek or teardown.
            Locker locker { m_lock };
            while (!m_playing && m_audioStream && m_audio == &track && track.current(generation))
                m_resumed.wait(m_lock);
            if (!m_audioStream || m_audio != &track || !track.current(generation))
                return false;
            m_resumed.waitFor(m_lock, Seconds(static_cast<double>(pcm.size() / USER_AUDIO_CHANNELS) / USER_AUDIO_RATE));
        }
    }
    return true;
}

void MediaRendererSOS2::flushVideo()
{
    Locker locker { m_lock };
    m_frames.clear();
    m_showFirstFrame = true;
    m_frameTaken.notifyAll();
}

void MediaRendererSOS2::flushAudio()
{
    Locker locker { m_lock };
    // The clock waits where it is for the audio enqueued next.
    m_anchorTime = clockTime();
    if (m_audioStream)
        sos2_audio_flush(m_audioStream);
    m_audioAnchored = false;
    m_audioDrained = false;
    if (std::exchange(m_audioFinished, false))
        m_anchorWall.reset();
    m_resumed.notifyAll();
}

void MediaRendererSOS2::audioDrained(Track& track, unsigned generation)
{
    Locker locker { m_lock };
    if (m_audio == &track && track.current(generation))
        m_audioDrained = true;
}

// Without a decoder, the stream would never start the clock.
void MediaRendererSOS2::audioFailed(Track& track)
{
    Locker locker { m_lock };
    if (m_audio != &track || !m_audioStream)
        return;
    followMonotonicTime();
    sos2_audio_close(std::exchange(m_audioStream, 0));
}

MediaRendererSOS2::Track::Track(MediaRendererSOS2& renderer, const ISOBMFFParserSOS2::Track& info, const AVCodecParameters* parameters, bool active)
    : m_renderer(&renderer)
    , m_info(info)
    , m_active(active)
    , m_queueLimit(info.kind == ISOBMFFParserSOS2::Kind::Video ? videoQueueLimit : audioQueueLimit)
{
    if (parameters && (m_parameters = avcodec_parameters_alloc()) && avcodec_parameters_copy(m_parameters, parameters) < 0)
        avcodec_parameters_free(&m_parameters);
}

// A video track's converted frames' pixels, megabytes a frame: kept for the
// track's next frames of the same size rather than allocated and freed each
// frame. A frame on show holds a reference, so the pool may outlive the track.
class MediaRendererSOS2::Track::FramePool : public ThreadSafeRefCounted<FramePool> {
public:
    static Ref<FramePool> create() { return adoptRef(*new FramePool); }

    ~FramePool()
    {
        for (auto* buffer : m_buffers)
            fastFree(buffer);
    }

    void* take(size_t bytes)
    {
        {
            Locker locker { m_lock };
            if (bytes == m_bytes && !m_buffers.isEmpty())
                return m_buffers.takeLast();
            if (bytes != m_bytes) {
                for (auto* buffer : m_buffers)
                    fastFree(buffer);
                m_buffers.clear();
                m_bytes = bytes;
            }
        }
        void* buffer = nullptr;
        if (!tryFastMalloc(bytes).getValue(buffer))
            return nullptr;
        return buffer;
    }

    // At most a full queue and the frame on show are kept.
    void give(void* buffer, size_t bytes)
    {
        {
            Locker locker { m_lock };
            if (bytes == m_bytes && m_buffers.size() <= maximumFrames) {
                m_buffers.append(buffer);
                return;
            }
        }
        fastFree(buffer);
    }

private:
    Lock m_lock;
    size_t m_bytes WTF_GUARDED_BY_LOCK(m_lock) { 0 };
    Vector<void*> m_buffers WTF_GUARDED_BY_LOCK(m_lock);
};

MediaRendererSOS2::Track::~Track()
{
    avcodec_parameters_free(&m_parameters);
}

void MediaRendererSOS2::Track::start()
{
    m_thread = Thread::create(isVideo() ? "SOS2 video decoder"_s : "SOS2 audio decoder"_s, [protectedThis = Ref { *this }] {
        protectedThis->run();
    });
}

void MediaRendererSOS2::Track::stop()
{
    {
        Locker locker { m_lock };
        m_stopping = true;
        m_queue.clear();
        m_readyCallbacks.clear();
        m_condition.notifyAll();
    }
    if (RefPtr thread = std::exchange(m_thread, nullptr))
        thread->waitForCompletion();
    m_renderer = nullptr;
}

void MediaRendererSOS2::Track::enqueue(Ref<MediaSampleSOS2>&& sample)
{
    Locker locker { m_lock };
    if (m_stopping)
        return;
    if (!sample->isNonDisplaying())
        m_firstShownTime = std::min(m_firstShownTime, microseconds(sample->presentationTime()));
    m_queue.append(WTF::move(sample));
    m_endOfStream = false;
    m_condition.notifyAll();
}

void MediaRendererSOS2::Track::flush()
{
    {
        Locker locker { m_lock };
        invalidate();
    }
    RefPtr renderer = m_renderer;
    if (!m_active || !renderer)
        return;
    if (isVideo())
        renderer->flushVideo();
    else
        renderer->flushAudio();
}

// The queue goes too: a sample takes the generation current when the decoder
// thread takes it.
void MediaRendererSOS2::Track::invalidate()
{
    ++m_generation;
    m_queue.clear();
    m_endOfStream = false;
    m_firstShownTime = INT64_MAX;
    m_condition.notifyAll();
    notifyReady();
}

void MediaRendererSOS2::Track::endOfStream()
{
    Locker locker { m_lock };
    m_endOfStream = true;
    m_condition.notifyAll();
}

bool MediaRendererSOS2::Track::isReadyForMoreSamples()
{
    Locker locker { m_lock };
    return m_queue.size() < m_queueLimit;
}

void MediaRendererSOS2::Track::whenReadyForMoreSamples(Function<void()>&& callback)
{
    Locker locker { m_lock };
    if (m_stopping)
        return;
    m_readyCallbacks.append(WTF::move(callback));
    notifyReady();
}

bool MediaRendererSOS2::Track::waitForRoom(const std::atomic<bool>& interrupted)
{
    Locker locker { m_lock };
    while (!m_stopping && !interrupted && m_queue.size() >= m_queueLimit) {
        m_waitingForRoom = true;
        m_condition.wait(m_lock);
    }
    m_waitingForRoom = false;
    return !m_stopping && !interrupted;
}

void MediaRendererSOS2::Track::wake()
{
    Locker locker { m_lock };
    m_condition.notifyAll();
}

// Once the queue is half empty, so that the source buffer refills it in
// batches rather than one sample per decode.
void MediaRendererSOS2::Track::notifyReady()
{
    if (m_readyCallbacks.isEmpty() || m_queue.size() > m_queueLimit / 2)
        return;
    callOnMainThread([callbacks = std::exchange(m_readyCallbacks, { })]() mutable {
        for (auto& callback : callbacks)
            callback();
    });
}

bool MediaRendererSOS2::Track::current(unsigned generation)
{
    Locker locker { m_lock };
    return !m_stopping && generation == m_generation;
}

bool MediaRendererSOS2::Track::openDecoder(std::span<const uint8_t> configuration)
{
    avcodec_free_context(&m_context);
    freeResampler();
    m_configuration = Vector<uint8_t>(configuration);
    const AVCodec* codec = avcodec_find_decoder(m_parameters ? m_parameters->codec_id : isVideo() ? AV_CODEC_ID_H264 : AV_CODEC_ID_AAC);
    m_context = codec ? avcodec_alloc_context3(codec) : nullptr;
    if (!m_packet)
        m_packet = av_packet_alloc();
    if (!m_frame)
        m_frame = av_frame_alloc();
    if (!m_context || !m_packet || !m_frame)
        return false;
    if (m_parameters) {
        if (avcodec_parameters_to_context(m_context, m_parameters) < 0)
            return false;
    } else if (!configuration.empty()) {
        m_context->extradata = static_cast<uint8_t*>(av_mallocz(configuration.size() + AV_INPUT_BUFFER_PADDING_SIZE));
        if (!m_context->extradata)
            return false;
        memcpy(m_context->extradata, configuration.data(), configuration.size());
        m_context->extradata_size = static_cast<int>(configuration.size());
    }
    m_context->pkt_timebase = AVRational { 1, 1000000 };
    if (isVideo()) {
        // Frames decode in parallel on the CPUs the page has, four at most.
        m_context->thread_count = std::clamp(static_cast<int>(sysconf(_SC_NPROCESSORS_ONLN)), 1, 4);
        m_context->thread_type = FF_THREAD_FRAME;
    }
    return avcodec_open2(m_context, codec, nullptr) >= 0;
}

void MediaRendererSOS2::Track::run()
{
    bool opened = m_active && openDecoder(m_info.extradata.span());
    if (m_active && !opened && !isVideo())
        m_renderer->audioFailed(*this);
    while (true) {
        RefPtr<MediaSampleSOS2> sample;
        unsigned generation;
        {
            Locker locker { m_lock };
            while (!m_stopping && m_queue.isEmpty() && !(m_endOfStream && !m_drained))
                m_condition.wait(m_lock);
            if (m_stopping)
                break;
            generation = m_generation;
            if (!m_queue.isEmpty()) {
                sample = m_queue.takeFirst();
                notifyReady();
                if (m_waitingForRoom)
                    m_condition.notifyAll();
            }
        }
        // A quality switch brings its own decoder configuration.
        if (m_active && sample && !equalSpans(sample->configuration().span(), m_configuration.span())) {
            opened = openDecoder(sample->configuration().span());
            m_drained = false;
            if (!opened && !isVideo())
                m_renderer->audioFailed(*this);
        }
        // Inactive or without a decoder, a track only consumes its samples.
        if (!opened) {
            if (!sample)
                m_drained = true;
            continue;
        }
        if (generation != m_decoderGeneration || (m_drained && sample)) {
            avcodec_flush_buffers(m_context);
            if (generation != m_decoderGeneration)
                freeResampler();
            m_decoderGeneration = generation;
            m_drained = false;
        }
        decode(sample.get(), generation);
        if (!sample) {
            m_drained = true;
            if (!isVideo())
                m_renderer->audioDrained(*this, generation);
        }
    }
    avcodec_free_context(&m_context);
    av_packet_free(&m_packet);
    av_frame_free(&m_frame);
    sws_freeContext(std::exchange(m_converter, nullptr));
    av_freep(&m_planes[0]);
    freeResampler();
}

// One sample, or with none the decoder's remaining frames at the end of
// the stream.
void MediaRendererSOS2::Track::decode(MediaSampleSOS2* sample, unsigned generation)
{
    if (sample) {
        auto data = sample->data();
        if (data.size() > static_cast<size_t>(INT_MAX) || av_new_packet(m_packet, static_cast<int>(data.size())) < 0)
            return;
        if (!data.empty())
            memcpy(m_packet->data, data.data(), data.size());
        m_packet->pts = microseconds(sample->presentationTime());
        m_packet->dts = microseconds(sample->decodeTime());
        m_packet->duration = microseconds(sample->duration());
        if (sample->isSync())
            m_packet->flags |= AV_PKT_FLAG_KEY;
    }
    // A decoder that is full takes the packet once its frames are taken.
    int result;
    while ((result = avcodec_send_packet(m_context, sample ? m_packet : nullptr)) == AVERROR(EAGAIN))
        output(generation);
    av_packet_unref(m_packet);
    if (result >= 0)
        output(generation);
}

void MediaRendererSOS2::Track::output(unsigned generation)
{
    while (avcodec_receive_frame(m_context, m_frame) >= 0) {
        if (current(generation)) {
            if (isVideo())
                outputVideo(generation);
            else
                outputAudio(generation);
        }
        av_frame_unref(m_frame);
    }
}

void MediaRendererSOS2::Track::outputVideo(unsigned generation)
{
    int64_t time = m_frame->best_effort_timestamp != AV_NOPTS_VALUE ? m_frame->best_effort_timestamp : m_frame->pts;
    {
        Locker locker { m_lock };
        if (time < m_firstShownTime)
            return;
    }
    RefPtr renderer = m_renderer;
    if (!renderer)
        return;
    if (m_frame->width <= 0 || m_frame->height <= 0 || m_frame->width > 16384 || m_frame->height > 16384)
        return;
    IntSize size = renderer->frameSize(m_frame->width, m_frame->height);
    if (size.width() <= 0 || size.height() <= 0 || size.width() > 16384 || size.height() > 16384)
        return;
    auto format = static_cast<AVPixelFormat>(m_frame->format);
    const uint8_t* const* source = m_frame->data;
    const int* sourceStrides = m_frame->linesize;
    int width = m_frame->width, height = m_frame->height;
    if ((format == AV_PIX_FMT_YUV420P || format == AV_PIX_FMT_YUVJ420P) && (width != size.width() || height != size.height())) {
        std::array<int, 3> planesSetup { size.width(), size.height(), format };
        if (planesSetup != m_planesSetup) {
            av_freep(&m_planes[0]);
            m_planesSetup = { };
            if (av_image_alloc(m_planes, m_planeStrides, size.width(), size.height(), format, 64) < 0)
                return;
            m_planesSetup = planesSetup;
        }
        m_yuvScaler.scale(m_frame->data, m_frame->linesize, { width, height }, m_planes, m_planeStrides, size);
        source = m_planes;
        sourceStrides = m_planeStrides;
        width = size.width();
        height = size.height();
    }
    // FFmpeg's NEON conversion takes rows of whole 16-pixel groups, else C
    // code converts: an unscaled 4:2:0 frame converts that much wider where
    // its planes have the room (one 853 pixels wide, across the phones'
    // pages, as 864), and the image keeps its own width in the longer rows.
    int convertWidth = width;
    if ((format == AV_PIX_FMT_YUV420P || format == AV_PIX_FMT_YUVJ420P) && width == size.width() && height == size.height()) {
        int wider = (width + 15) & ~15;
        if (sourceStrides[0] >= wider && sourceStrides[1] >= wider / 2 && sourceStrides[2] >= wider / 2)
            convertWidth = wider;
    }
    int outputWidth = convertWidth == width ? size.width() : convertWidth;
    if (outputWidth <= 0 || outputWidth > 16384)
        return;
    m_converter = sws_getCachedContext(m_converter, convertWidth, height, format,
        outputWidth, size.height(), AV_PIX_FMT_BGRA, SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!m_converter)
        return;
    // HD video is BT.709, which the scaler does not assume.
    bool fullRange = m_frame->color_range == AVCOL_RANGE_JPEG;
    int colorspace = m_frame->colorspace == AVCOL_SPC_BT709 || (m_frame->colorspace == AVCOL_SPC_UNSPECIFIED && m_frame->height > 576) ? SWS_CS_ITU709 : SWS_CS_DEFAULT;
    std::array<int, 7> setup { convertWidth, height, m_frame->format, outputWidth, size.height(), colorspace, fullRange };
    if (setup != m_scalerSetup) {
        sws_setColorspaceDetails(m_converter, sws_getCoefficients(colorspace), fullRange, sws_getCoefficients(SWS_CS_DEFAULT), 1, 0, 1 << 16, 1 << 16);
        m_scalerSetup = setup;
    }
    // Pad rows to 128 bytes so FFmpeg's SIMD converters never write past a narrow buffer.
    CheckedSize checkedRow = CheckedSize(static_cast<size_t>(outputWidth)) * 4u;
    if (checkedRow.hasOverflowed() || checkedRow.value() > static_cast<size_t>(INT_MAX) - 128)
        return;
    size_t stride = roundUpToMultipleOf<128>(checkedRow.value());
    CheckedSize checkedBytes = CheckedSize(stride) * static_cast<size_t>(size.height());
    if (stride > static_cast<size_t>(INT_MAX) || checkedBytes.hasOverflowed())
        return;
    size_t bytes = checkedBytes.value();
    if (!m_framePool)
        m_framePool = FramePool::create();
    auto* pixels = static_cast<uint8_t*>(m_framePool->take(bytes));
    if (!pixels)
        return;
    uint8_t* planes[4] = { pixels, nullptr, nullptr, nullptr };
    int strides[4] = { static_cast<int>(stride), 0, 0, 0 };
    sws_scale(m_converter, source, sourceStrides, 0, height, planes, strides);
    auto info = SkImageInfo::Make(size.width(), size.height(), kBGRA_8888_SkColorType, kOpaque_SkAlphaType, SkColorSpace::MakeSRGB());
    struct Release {
        Ref<FramePool> pool;
        size_t bytes;
    };
    auto* release = new Release { *m_framePool, bytes };
    auto image = SkImages::RasterFromPixmap(SkPixmap(info, pixels, stride), [](const void* pixels, void* context) {
        std::unique_ptr<Release> release(static_cast<Release*>(context));
        release->pool->give(const_cast<void*>(pixels), release->bytes);
    }, release);
    if (!image) {
        m_framePool->give(pixels, bytes);
        delete release;
        return;
    }
    renderer->pushFrame(*this, generation, { MediaTime(time, 1000000), WTF::move(image), { m_frame->width, m_frame->height } });
}

void MediaRendererSOS2::Track::outputAudio(unsigned generation)
{
    int64_t time = m_frame->best_effort_timestamp != AV_NOPTS_VALUE ? m_frame->best_effort_timestamp : m_frame->pts;
    {
        Locker locker { m_lock };
        if (time < m_firstShownTime)
            return;
    }
    RefPtr renderer = m_renderer;
    if (!renderer)
        return;
    // AAC changes channels or rate within one configuration (an ADTS header,
    // an in-band PCE): a resampler made for other input would read planes the
    // frame does not have, or play it at the wrong speed.
    if (m_resampler && (av_channel_layout_compare(&m_resamplerLayout, &m_frame->ch_layout)
        || m_resamplerRate != m_frame->sample_rate || m_resamplerFormat != m_frame->format))
        freeResampler();
    if (!m_resampler) {
        AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
        auto format = static_cast<AVSampleFormat>(m_frame->format);
        if (swr_alloc_set_opts2(&m_resampler, &stereo, AV_SAMPLE_FMT_S16, USER_AUDIO_RATE,
            &m_frame->ch_layout, format, m_frame->sample_rate, 0, nullptr) < 0
            || swr_init(m_resampler) < 0
            || av_channel_layout_copy(&m_resamplerLayout, &m_frame->ch_layout) < 0) {
            freeResampler();
            return;
        }
        m_resamplerRate = m_frame->sample_rate;
        m_resamplerFormat = m_frame->format;
    }
    int capacity = swr_get_out_samples(m_resampler, m_frame->nb_samples);
    if (capacity <= 0 || capacity > static_cast<int>(USER_AUDIO_RATE * 10))
        return;
    size_t samplesNeeded = static_cast<size_t>(capacity) * USER_AUDIO_CHANNELS;
    if (samplesNeeded > m_pcm.size() && !m_pcm.tryGrow(samplesNeeded))
        return;
    if (samplesNeeded < m_pcm.size())
        m_pcm.shrink(samplesNeeded);
    auto* out = reinterpret_cast<uint8_t*>(m_pcm.mutableSpan().data());
    int count = swr_convert(m_resampler, &out, capacity, const_cast<const uint8_t**>(m_frame->extended_data), m_frame->nb_samples);
    if (count <= 0)
        return;
    renderer->writeAudio(*this, generation, time, m_pcm.span().first(static_cast<size_t>(count) * USER_AUDIO_CHANNELS));
}

// The layout's copy may hold a channel map of its own.
void MediaRendererSOS2::Track::freeResampler()
{
    swr_free(&m_resampler);
    av_channel_layout_uninit(&m_resamplerLayout);
}

} // namespace WebCore

#endif // ENABLE(MEDIA_SOURCE)
