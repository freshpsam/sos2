#pragma once

#include "AudioQueueSOS2.h"
#include "FFmpegSOS2.h"
#include "FloatSize.h"
#include "ISOBMFFParserSOS2.h"
#include "IntSize.h"
#include "NativeImage.h"
#include "PlatformImage.h"
#include "ThreadBudgetSOS2.h"
#include "YUVScalerSOS2.h"
#include <array>
#include <optional>
#include <wtf/Condition.h>
#include <wtf/Deque.h>
#include <wtf/Function.h>
#include <wtf/Lock.h>
#include <wtf/MediaTime.h>
#include <wtf/MonotonicTime.h>
#include <wtf/ThreadSafeRefCounted.h>
#include <wtf/Threading.h>

namespace WebCore {

class MediaSampleSOS2;

// Decodes and presents what a player's source buffers, or its media file's
// demuxer (MediaFileSOS2), enqueue. Each track decodes on a thread of its own
// with FFmpeg. Audio goes through a queue of the renderer's own
// (AudioQueueSOS2), whose progress is the clock; without audio, or a decoder
// for it, monotonic time is. Where a file's sound starts late, has a gap or
// ends before its picture, silence takes its place. Video frames wait,
// converted to BGRA at the size the page shows them, until the clock reaches
// them.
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
        // For a media file, whose demuxer adds a sample as each is taken:
        // this many make a full queue.
        size_t fullQueue() const { return m_queueLimit - m_queueLimit / 8; }
        bool isFull();
        // Once a full queue of the other track's samples came after its last
        // one (passed) and its own is empty, a track is in a gap, until its
        // next sample: it starts later, pauses or ended.
        bool inGap(bool passed);
        // Everything is decoded, in a gap or at the end.
        bool ranOut();

    private:
        friend class MediaRendererSOS2;
        Track(MediaRendererSOS2&, const ISOBMFFParserSOS2::Track&, const AVCodecParameters*, bool active);

        void start(MediaThreadsSOS2&&);
        void stop();
        void run();
        bool openDecoder(std::span<const uint8_t> configuration);
        void closeDecoder();
        static int getPicture(AVCodecContext*, AVFrame*, int flags); // on its threads, one at a time
        // Until there is memory for a video decoder's pictures; false once the
        // track rests or stops.
        bool waitForMemory();
        void decode(MediaSampleSOS2*, unsigned generation);
        void output(unsigned generation);
        void outputVideo(unsigned generation, int64_t time);
        void outputAudio(unsigned generation, int64_t time);
        void freeResampler();
        bool current(unsigned generation);
        // Of a picture decoded at that size, with pixels of that shape; 0:
        // square.
        FloatSize naturalSize(const IntSize& decoded, double pixelRatio) const;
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
        bool m_resting WTF_GUARDED_BY_LOCK(m_lock) { false }; // the renderer's rest()
        bool m_inGap WTF_GUARDED_BY_LOCK(m_lock) { false };
        bool m_idle WTF_GUARDED_BY_LOCK(m_lock) { false }; // the decoder thread waits for a sample
        // The earliest presentation time of a sample to show since the last
        // flush, in microseconds: output before it was only decoded to reach it.
        int64_t m_firstShownTime WTF_GUARDED_BY_LOCK(m_lock) { INT64_MAX };
        RefPtr<Thread> m_thread;

        // The decoder thread's own.
        AVCodecContext* m_context { nullptr };
        std::optional<MediaThreadsSOS2> m_frameThreads; // m_context's
        AVPacket* m_packet { nullptr };
        AVFrame* m_frame { nullptr };
        AVBufferPool* m_pictures { nullptr };
        int m_pictureSize { 0 }; // of m_pictures' in bytes
        std::atomic<unsigned> m_pictureCount { 0 }; // in m_pictures
        unsigned m_outputPictures { 0 };
        // A 4:2:0 frame is scaled in YUV (m_yuvScaler, into m_planes), then
        // converted to RGB at the size shown (m_converter, FFmpeg's NEON
        // code for unscaled YUV): FFmpeg scaling straight to packed RGB runs
        // C code, 70 ms a 480p frame on the Nexus 5. Other formats convert in
        // one step.
        YUVScalerSOS2 m_yuvScaler;
        SwsContext* m_converter { nullptr };
        std::array<int, 7> m_scalerSetup { }; // what m_converter's colorspace was set for
        uint8_t* m_planes[4] { };
        int m_planeStrides[4] { };
        std::array<int, 3> m_planesSetup { }; // m_planes' width, height and format
        double m_pixelRatio { 0 }; // the last sample's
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

    // The thread is the track's decoder's.
    Ref<Track> addTrack(const ISOBMFFParserSOS2::Track&, MediaThreadsSOS2&& thread, const AVCodecParameters* = nullptr);
    // Stops a source buffer's track, which leaves room for another active one.
    void removeTrack(Track&);
    void shutdown();

    void play();
    void pause();
    // The clock waits at time until media from there arrives. Every track
    // drops its queue, and the sound that waits goes as well: the source
    // buffers enqueue from time again.
    void seek(const MediaTime&);
    // Closes the decoders, with their threads and pictures but for the frame
    // on show, out of view at the video's own size, and small if it plays, as
    // it then decodes again once it is seen. The next seek opens them again.
    void rest(bool inView, bool playing);
    // The pictures of all of a page's videos share a part of its memory, also
    // the frames of those that rest. A decoder takes what is to spare; where
    // that is too little it waits until the player takes what it needs, after
    // other videos gave theirs back, or whatever is left once none decodes.
    enum class Memory : uint8_t { Spare, Needed, Alone };
    bool takeMemory(Memory);
    // Videos that play unnoticed should give theirs back, by what they need it
    // for: they leave the page more of what is only to spare.
    static bool isMemoryShort(Memory);
    // The rest of the page has some of what they may take.
    static bool isShareReduced();
    bool waitsForMemory() const { return m_waitsForMemory; }
    // Its decoder waits, or its pictures' size changed with the page's layout.
    bool needsMemory() const;
    // Its video decoder has some that only make it faster.
    bool hasExtraThreads() const { return m_hasExtraThreads; }
    MediaTime currentTime() const { Locker locker { m_lock }; return clockTime(); }
    bool timeIsProgressing() const { Locker locker { m_lock }; return clockRuns(); }
    // The element's, for the sound already queued as well.
    void setVolume(float);
    void setMuted(bool);
    // The size the page paints video at: frames are converted to it.
    void setOutputSize(const IntSize& size) { Locker locker { m_lock }; m_outputSize = size; }
    // The size of its pictures as they are meant to be seen: their pixels may
    // not be square, and phones store them as they were held.
    FloatSize naturalSize() const;
    // About what the pictures of its video take while it decodes, in bytes.
    uint64_t memoryCost() const;
    bool hasAudio() const { Locker locker { m_lock }; return !!m_audio; }
    bool hasVideo() const { Locker locker { m_lock }; return !!m_video; }
    bool isSilent() const { Locker locker { m_lock }; return !m_audio || m_muted || !m_volume; }

    // At each display frame, from the main thread or from the browser's video
    // presenter (programs/browser/view.h), which shows frames while the
    // main thread runs scripts: takes the newest decoded video frame the clock
    // has reached, ahead by the display's delay while it follows the sound.
    // True when the frame to show changed.
    bool advance();
    // Since the last seek, video ran out before it had a frame to show: it
    // starts later or ended, or its decoder holds the last ones back until
    // more follow.
    bool pictureMissing() const { Locker locker { m_lock }; return m_pictureMissing; }
    RefPtr<NativeImage> currentFrame() const { Locker locker { m_lock }; return m_current; }
    bool currentFrameIsSmall() const { Locker locker { m_lock }; return m_currentIsSmall; } // since rest()
    MediaTime currentFrameTime() const { Locker locker { m_lock }; return m_currentTime; }
    unsigned shownFrames() const { Locker locker { m_lock }; return m_shownFrames; }
    unsigned droppedFrames() const { Locker locker { m_lock }; return m_droppedFrames; }

private:
    MediaRendererSOS2() = default;

    struct Frame {
        MediaTime time;
        PlatformImagePtr image;
        IntSize decodedSize;
        FloatSize naturalSize;
    };

    bool followsAudio() const WTF_REQUIRES_LOCK(m_lock) { return m_audio && !m_audioFailed; }
    bool clockRuns() const WTF_REQUIRES_LOCK(m_lock) { return m_playing && (followsAudio() ? m_audioAnchored : !!m_anchorWall); }
    // While it follows the sound, *displayDelay (when given) is how long the
    // display takes to show a frame (user_audio_status.display_us).
    MediaTime clockTime(uint32_t* displayDelay = nullptr) const WTF_REQUIRES_LOCK(m_lock);
    // Before the clock stops following audio: it goes on in monotonic time.
    void followMonotonicTime() WTF_REQUIRES_LOCK(m_lock);
    // Starts the clock at the next frame of sound queued, with sound from start
    // on (infinite: none is known yet).
    void anchorAudio(const user_audio_status&, MediaTime start) WTF_REQUIRES_LOCK(m_lock);
    // In place of sound that ran out: it keeps the clock going.
    void playSilence() WTF_REQUIRES_LOCK(m_lock);
    void updateSound() WTF_REQUIRES_LOCK(m_lock);
    // Decoder threads: false once the track's generation moved on.
    bool pushFrame(Track&, unsigned generation, Frame&&);
    bool writeAudio(Track&, unsigned generation, int64_t time, std::span<const int16_t>);
    void audioFailed(Track&);
    void returnMemory(uint64_t kept);
    void dropFrames() WTF_REQUIRES_LOCK(m_lock);
    void flushVideo();
    void flushAudio();
    IntSize decodedSize() const;
    // Of what is converted for the page, for a picture of that size upright.
    IntSize frameSize(const IntSize&) const;

    mutable Lock m_lock;
    Condition m_frameTaken;
    Condition m_resumed; // the audio decoder waits for playback while paused
    Vector<Ref<Track>> m_tracks WTF_GUARDED_BY_LOCK(m_lock);
    RefPtr<Track> m_audio WTF_GUARDED_BY_LOCK(m_lock);
    RefPtr<Track> m_video WTF_GUARDED_BY_LOCK(m_lock);
    Vector<Frame> m_frames WTF_GUARDED_BY_LOCK(m_lock);
    bool m_showFirstFrame WTF_GUARDED_BY_LOCK(m_lock) { true }; // since the last seek or flush
    bool m_pictureMissing WTF_GUARDED_BY_LOCK(m_lock) { false };
    bool m_playing WTF_GUARDED_BY_LOCK(m_lock) { false };
    bool m_shutDown WTF_GUARDED_BY_LOCK(m_lock) { false };
    mutable AudioQueueSOS2 m_sound WTF_GUARDED_BY_LOCK(m_lock);
    bool m_audioFailed WTF_GUARDED_BY_LOCK(m_lock) { false }; // m_audio has no decoder
    // The next sound follows none: it goes exactly where its time is.
    bool m_placeSound WTF_GUARDED_BY_LOCK(m_lock) { false };
    // The clock: m_anchorTime once m_anchorPosition frames of m_sound were
    // heard, or at m_anchorWall without audio.
    MediaTime m_anchorTime WTF_GUARDED_BY_LOCK(m_lock) { MediaTime::zeroTime() };
    bool m_audioAnchored WTF_GUARDED_BY_LOCK(m_lock) { false };
    uint64_t m_anchorPosition WTF_GUARDED_BY_LOCK(m_lock) { 0 };
    // The most frames heard since the anchor: silence the device plays when
    // the queue runs short counts as latency until it is heard.
    mutable uint64_t m_heard WTF_GUARDED_BY_LOCK(m_lock) { 0 };
    std::optional<MonotonicTime> m_anchorWall WTF_GUARDED_BY_LOCK(m_lock);
    IntSize m_outputSize WTF_GUARDED_BY_LOCK(m_lock);
    float m_volume WTF_GUARDED_BY_LOCK(m_lock) { 1 };
    bool m_muted WTF_GUARDED_BY_LOCK(m_lock) { false };

    // The frame shown, which advance() takes on either thread.
    RefPtr<NativeImage> m_current WTF_GUARDED_BY_LOCK(m_lock);
    bool m_currentIsSmall WTF_GUARDED_BY_LOCK(m_lock) { false };
    MediaTime m_currentTime WTF_GUARDED_BY_LOCK(m_lock); // of the frame shown
    IntSize m_decodedSize WTF_GUARDED_BY_LOCK(m_lock); // of the frame shown
    FloatSize m_naturalSize WTF_GUARDED_BY_LOCK(m_lock); // of the frame shown
    unsigned m_shownFrames WTF_GUARDED_BY_LOCK(m_lock) { 0 };
    unsigned m_droppedFrames WTF_GUARDED_BY_LOCK(m_lock) { 0 };
    std::atomic<unsigned> m_decoderPictures { 10 }; // that the decoder keeps, before it counted them
    // Both change under takeMemory()'s lock.
    uint64_t m_memoryTaken { 0 };
    std::atomic<bool> m_decoding { false }; // it took what decoding needs
    std::atomic<bool> m_waitsForMemory { false };
    std::atomic<bool> m_hasExtraThreads { false };
};

} // namespace WebCore
