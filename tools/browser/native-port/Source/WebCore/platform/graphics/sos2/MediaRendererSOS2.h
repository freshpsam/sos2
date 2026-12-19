#pragma once

#if ENABLE(MEDIA_SOURCE)

#include "FloatSize.h"
#include "ISOBMFFParserSOS2.h"
#include "IntSize.h"
#include "NativeImage.h"
#include "PlatformImage.h"
#include "YUVScalerSOS2.h"
#include <array>
#include <wtf/Condition.h>
#include <wtf/Deque.h>
#include <wtf/Function.h>
#include <wtf/Lock.h>
#include <wtf/MediaTime.h>
#include <wtf/MonotonicTime.h>
#include <wtf/ThreadSafeRefCounted.h>
#include <wtf/Threading.h>

// For a track's copy of its resampler's input layout.
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
extern "C" {
#include <libavutil/channel_layout.h>
}
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END

struct AVCodecContext;
struct AVCodecParameters;
struct AVFrame;
struct AVPacket;
struct SwrContext;
struct SwsContext;

namespace WebCore {

class MediaSampleSOS2;

// Decodes and presents what a player's source buffers, or its media file's
// demuxer (MediaFileSOS2), enqueue. Each track decodes on a thread of its own
// with FFmpeg. Audio goes to an SOS2 audio stream of the renderer's own,
// whose progress is the clock; without audio, or a stream for it, monotonic
// time is. Video frames wait, converted to BGRA at the size the page shows
// them, until the clock reaches them.
class MediaRendererSOS2 : public ThreadSafeRefCounted<MediaRendererSOS2> {
public:
    // What the devices decode in real time: the tablet's 2 GHz Cortex-A53s
    // (seven for a page) and the phone's 1.2 GHz ones (three). Pages asking
    // about larger video (YouTube's quality menu does) are told it is
    // unsupported.
#if CPU(ADDRESS64)
    static constexpr unsigned maximumLongSide = 1280;
    static constexpr unsigned maximumShortSide = 720;
#else
    static constexpr unsigned maximumLongSide = 854;
    static constexpr unsigned maximumShortSide = 480;
#endif
    // Frames convert at the size the page shows them up to this many pixels
    // on every device, so that the video presenter, which shows only frames
    // of that size, takes them: a 4:3 video across the phones' pages is
    // 853x640, and where pages draw the screen's own pixels (sos2.scale=) a
    // 16:9 one across the Nexus 5's is 1811x1019. Larger ones keep their
    // decoded size, and the page's compositor scales them each frame, on the
    // main thread: a 320x240 video shown at 853x640 so drew 13 frames a second
    // on the Redmi 2 (2026-12-02).
    static constexpr unsigned maximumConvertedPixels = 1920 * 1080;

    static Ref<MediaRendererSOS2> create() { return adoptRef(*new MediaRendererSOS2); }
    ~MediaRendererSOS2();

    class Track : public ThreadSafeRefCounted<Track> {
    public:
        ~Track();

        bool isVideo() const { return m_info.kind == ISOBMFFParserSOS2::Kind::Video; }
        const ISOBMFFParserSOS2::Track& info() const { return m_info; }

        // Main thread, from the source buffer.
        void enqueue(Ref<MediaSampleSOS2>&&);
        void flush();
        void endOfStream();
        bool isReadyForMoreSamples();
        // Calls back on the main thread once the queue has room again.
        void whenReadyForMoreSamples(Function<void()>&&);

        // A media file's demuxer thread: waits for room in the queue. False
        // once the track stops or interrupted holds (wake() rechecks it).
        bool waitForRoom(const std::atomic<bool>& interrupted);
        void wake();

    private:
        friend class MediaRendererSOS2;
        Track(MediaRendererSOS2&, const ISOBMFFParserSOS2::Track&, const AVCodecParameters*, bool active);

        void start();
        void stop();
        void run();
        bool openDecoder(std::span<const uint8_t> configuration);
        void decode(MediaSampleSOS2*, unsigned generation);
        void output(unsigned generation);
        void outputVideo(unsigned generation);
        void outputAudio(unsigned generation);
        void freeResampler();
        bool current(unsigned generation);
        // Drops the queue and, with a new generation, what the decoder thread
        // took from it before (a flush, or the renderer's seek).
        void invalidate() WTF_REQUIRES_LOCK(m_lock);
        void notifyReady() WTF_REQUIRES_LOCK(m_lock);

        RefPtr<MediaRendererSOS2> m_renderer;
        const ISOBMFFParserSOS2::Track m_info;
        // A media file's stream: the decoder is set up from it rather than
        // as H.264 or AAC with the samples' configuration.
        AVCodecParameters* m_parameters { nullptr };
        const bool m_active; // the renderer plays one audio and one video track
        const size_t m_queueLimit;

        Lock m_lock;
        Condition m_condition;
        Deque<Ref<MediaSampleSOS2>> m_queue WTF_GUARDED_BY_LOCK(m_lock);
        Vector<Function<void()>> m_readyCallbacks WTF_GUARDED_BY_LOCK(m_lock);
        unsigned m_generation WTF_GUARDED_BY_LOCK(m_lock) { 0 };
        bool m_endOfStream WTF_GUARDED_BY_LOCK(m_lock) { false };
        bool m_stopping WTF_GUARDED_BY_LOCK(m_lock) { false };
        bool m_waitingForRoom WTF_GUARDED_BY_LOCK(m_lock) { false };
        // The earliest presentation time of a sample to show since the last
        // flush, in microseconds: output before it was only decoded to reach it.
        int64_t m_firstShownTime WTF_GUARDED_BY_LOCK(m_lock) { INT64_MAX };
        RefPtr<Thread> m_thread;

        // The decoder thread's own.
        AVCodecContext* m_context { nullptr };
        AVPacket* m_packet { nullptr };
        AVFrame* m_frame { nullptr };
        // A 4:2:0 frame is scaled in YUV (m_yuvScaler, into m_planes), then
        // converted to RGB at the size shown (m_converter, FFmpeg's NEON
        // code for unscaled YUV, into m_framePool's buffers): FFmpeg scaling
        // straight to packed RGB runs C code, 70 ms a 480p frame on the
        // Nexus 5. Other formats convert in one step.
        class FramePool;
        RefPtr<FramePool> m_framePool;
        YUVScalerSOS2 m_yuvScaler;
        SwsContext* m_converter { nullptr };
        std::array<int, 7> m_scalerSetup { }; // what m_converter's colorspace was set for
        uint8_t* m_planes[4] { };
        int m_planeStrides[4] { };
        std::array<int, 3> m_planesSetup { }; // m_planes' width, height and format
        SwrContext* m_resampler { nullptr };
        // What m_resampler converts from (outputAudio remakes it on a change).
        AVChannelLayout m_resamplerLayout { };
        int m_resamplerRate { 0 };
        int m_resamplerFormat { 0 };
        Vector<int16_t> m_pcm;
        Vector<uint8_t> m_configuration;
        unsigned m_decoderGeneration { 0 };
        bool m_drained { false };
    };

    Ref<Track> addTrack(const ISOBMFFParserSOS2::Track&, const AVCodecParameters* = nullptr);
    // Stops a source buffer's track, which leaves room for another active one.
    void removeTrack(Track&);
    void shutdown();

    void play();
    void pause();
    // The clock waits at time until media from there arrives. Every track
    // drops its queue, and the audio stream its queued sound: the source
    // buffers enqueue from time again.
    void seek(const MediaTime&);
    MediaTime currentTime() const;
    bool timeIsProgressing() const;
    // The element's: the kernel scales the audio stream as it mixes it, so a
    // change reaches the sound already queued as well.
    void setVolume(float);
    void setMuted(bool);
    // The size the page paints video at: frames are converted to it.
    void setOutputSize(const IntSize&);
    FloatSize naturalSize() const;
    bool hasAudio() const;
    bool hasVideo() const;

    // At each display frame, from the main thread or from the browser's video
    // presenter (programs/browser/web_main.cpp), which shows frames while the
    // main thread runs scripts: takes the newest decoded video frame the clock
    // has reached, ahead by the display's delay while it follows the sound.
    // True when the frame to show changed.
    bool advance();
    RefPtr<NativeImage> currentFrame() const;
    MediaTime currentFrameTime() const;
    unsigned shownFrames() const;
    unsigned droppedFrames() const;

private:
    MediaRendererSOS2() = default;

    struct Frame {
        MediaTime time;
        PlatformImagePtr image;
        IntSize decodedSize;
    };

    bool followsAudio() const WTF_REQUIRES_LOCK(m_lock) { return m_audio && m_audioStream && !m_audioFinished; }
    // While it follows the sound, *displayDelay (when given) is how long the
    // display takes to show a frame (user_audio_status.display_us).
    MediaTime clockTime(uint32_t* displayDelay = nullptr) const WTF_REQUIRES_LOCK(m_lock);
    // Before the clock stops following audio: it goes on in monotonic time.
    void followMonotonicTime() WTF_REQUIRES_LOCK(m_lock);
    void applyVolume() WTF_REQUIRES_LOCK(m_lock);
    // Decoder threads: false once the track's generation moved on.
    bool pushFrame(Track&, unsigned generation, Frame&&);
    bool writeAudio(Track&, unsigned generation, int64_t time, std::span<const int16_t>);
    void audioDrained(Track&, unsigned generation);
    void audioFailed(Track&);
    void flushVideo();
    void flushAudio();
    IntSize frameSize(int width, int height) const;

    mutable Lock m_lock;
    Condition m_frameTaken;
    Condition m_resumed; // the audio decoder waits for playback while paused
    Vector<Ref<Track>> m_tracks WTF_GUARDED_BY_LOCK(m_lock);
    RefPtr<Track> m_audio WTF_GUARDED_BY_LOCK(m_lock);
    RefPtr<Track> m_video WTF_GUARDED_BY_LOCK(m_lock);
    Vector<Frame> m_frames WTF_GUARDED_BY_LOCK(m_lock);
    bool m_showFirstFrame WTF_GUARDED_BY_LOCK(m_lock) { true }; // since the last seek or flush
    bool m_playing WTF_GUARDED_BY_LOCK(m_lock) { false };
    bool m_shutDown WTF_GUARDED_BY_LOCK(m_lock) { false };
    // The renderer's audio stream (sos2_audio_open), 0 without one.
    int m_audioStream WTF_GUARDED_BY_LOCK(m_lock) { 0 };
    // The active audio track decoded all it had at the end of the stream.
    bool m_audioDrained WTF_GUARDED_BY_LOCK(m_lock) { false };
    // ... and all of it was heard, so the clock follows monotonic time.
    bool m_audioFinished WTF_GUARDED_BY_LOCK(m_lock) { false };
    // The clock: m_anchorTime once the audio stream reached m_anchorPosition
    // frames heard, or at m_anchorWall without audio.
    MediaTime m_anchorTime WTF_GUARDED_BY_LOCK(m_lock) { MediaTime::zeroTime() };
    bool m_audioAnchored WTF_GUARDED_BY_LOCK(m_lock) { false };
    uint64_t m_anchorPosition WTF_GUARDED_BY_LOCK(m_lock) { 0 };
    // The most frames heard since the anchor: silence the device plays when
    // the stream runs short counts as latency until it is heard.
    mutable uint64_t m_heard WTF_GUARDED_BY_LOCK(m_lock) { 0 };
    std::optional<MonotonicTime> m_anchorWall WTF_GUARDED_BY_LOCK(m_lock);
    IntSize m_outputSize WTF_GUARDED_BY_LOCK(m_lock);
    float m_volume WTF_GUARDED_BY_LOCK(m_lock) { 1 };
    bool m_muted WTF_GUARDED_BY_LOCK(m_lock) { false };

    // The frame shown, which advance() takes on either thread.
    RefPtr<NativeImage> m_current WTF_GUARDED_BY_LOCK(m_lock);
    MediaTime m_currentTime WTF_GUARDED_BY_LOCK(m_lock); // of the frame shown
    IntSize m_decodedSize WTF_GUARDED_BY_LOCK(m_lock); // of the frame shown
    unsigned m_shownFrames WTF_GUARDED_BY_LOCK(m_lock) { 0 };
    unsigned m_droppedFrames WTF_GUARDED_BY_LOCK(m_lock) { 0 };
};

} // namespace WebCore

#endif // ENABLE(MEDIA_SOURCE)
