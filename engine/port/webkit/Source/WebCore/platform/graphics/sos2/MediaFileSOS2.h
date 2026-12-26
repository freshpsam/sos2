#pragma once

#include "MediaRendererSOS2.h"
#include "PlatformMediaResourceLoader.h"
#include <wtf/URL.h>

struct AVFormatContext;
struct AVPacket;

namespace WebCore {

class SharedBuffer;

// A media file (a video or audio element's src) that FFmpeg demuxes into the
// player's renderer. WebCore's loader downloads it into a cache of 64 KiB
// blocks, ahead of the demuxer and with Range requests where it moves, so
// that long files play without being held whole. A file whose server takes no
// ranges is kept: any part that is missing would take all of it again.
class MediaFileSOS2 final : public PlatformMediaResourceClient {
public:
    enum class Error : uint8_t { None, Network, Format };
    // Its demuxer, and a decoder for each of two tracks.
    static constexpr unsigned threadCount = 3;
    struct State {
        Error error { Error::None };
        bool metadata { false }; // the tracks are in the renderer
        bool atEnd { false }; // all to the end is enqueued since the last seek
        bool full { false }; // a track's queue is full
        bool loading { false }; // a download runs
        bool complete { false }; // the whole file is cached
        bool passedAccessControlCheck { false };
        unsigned seeked { 0 }; // the latest seek whose media is enqueued
        MediaTime duration;
        MediaTime start; // of the media enqueued since the last seek
        MediaTime end { MediaTime::invalidTime() };
        uint64_t received { 0 }; // bytes downloaded
        uint64_t cached { 0 }; // ... and still held
    };

    // changed runs on the main thread after the state changed.
    static Ref<MediaFileSOS2> create(MediaRendererSOS2& renderer, Function<void()>&& changed) { return adoptRef(*new MediaFileSOS2(renderer, WTF::move(changed))); }
    ~MediaFileSOS2();

    // Main thread.
    void load(Ref<PlatformMediaResourceLoader>&&, const URL&, MediaThreadsSOS2&&);
    void seek(const MediaTime&, unsigned id);
    // Downloads nothing until the next seek and frees a large cache, where any
    // part of the file can be read again.
    void rest();
    // Stops the download and the demuxer and takes the tracks out of the
    // renderer.
    void stop();
    State state();

private:
    MediaFileSOS2(MediaRendererSOS2&, Function<void()>&&);

    struct Block {
        uint64_t index;
        Vector<uint8_t> bytes; // from the block's start
    };
    struct Stream {
        int index;
        Ref<MediaRendererSOS2::Track> track;
        Ref<SharedBuffer> configuration; // none: the stream sets the decoder up
        int64_t next { 0 }; // microseconds: for a packet without a time
        // Since the last seek, under m_lock.
        int64_t end { INT64_MIN }; // of what was enqueued
        bool shown { false }; // a sample to show was enqueued
        size_t others { 0 }; // the other stream's samples to show since its last one
    };

    // PlatformMediaResourceClient, on the main thread.
    void responseReceived(PlatformMediaResource&, const ResourceResponse&, CompletionHandler<void(ShouldContinuePolicyCheck)>&&) final;
    bool shouldCacheResponse(PlatformMediaResource&, const ResourceResponse&) final { return false; }
    void dataReceived(PlatformMediaResource&, const SharedBuffer&) final;
    void accessControlCheckFailed(PlatformMediaResource& resource, const ResourceError& error) final { loadFailed(resource, error); }
    void loadFailed(PlatformMediaResource&, const ResourceError&) final;
    void loadFinished(PlatformMediaResource&, const NetworkLoadMetrics&) final;

    // Main thread: starts, moves or pauses the download for the demuxer.
    void schedule();
    void startDownload(uint64_t position);
    void stopDownload();
    void postSchedule() WTF_REQUIRES_LOCK(m_lock);
    void postChanged();
    // What the tracks have now, on either thread.
    void updateState() WTF_REQUIRES_LOCK(m_lock);
    Block* findBlock(uint64_t index) WTF_REQUIRES_LOCK(m_lock);
    Block* addBlock(uint64_t index) WTF_REQUIRES_LOCK(m_lock);
    std::optional<uint64_t> firstMissing(uint64_t position) WTF_REQUIRES_LOCK(m_lock);

    // The demuxer thread.
    void run();
    bool openTracks(AVFormatContext&);
    void demux(AVFormatContext&);
    void enqueue(AVFormatContext&, AVPacket&);
    void endOfStream();
    int read(uint8_t*, int size);
    int64_t seek(int64_t offset, int whence);

    const Ref<MediaRendererSOS2> m_renderer;
    Function<void()> m_changed;
    std::atomic<bool> m_changePosted { false };
    std::atomic<bool> m_reportedFull { false };

    // The main thread's.
    RefPtr<PlatformMediaResourceLoader> m_loader;
    RefPtr<PlatformMediaResource> m_resource;
    URL m_url;
    uint64_t m_requested { 0 }; // where the running download was asked to start
    uint64_t m_downloadPosition { 0 }; // the next byte it brings
    uint64_t m_skip { 0 }; // bytes before m_requested a server sent anyway
    bool m_rangesSupported { false };
    bool m_resting { false };
    bool m_stopped { false };

    MediaThreadsSOS2 m_trackThreads; // for openTracks()

    Lock m_lock;
    Condition m_condition; // data, a response, a failure or a command came
    Vector<Block> m_blocks WTF_GUARDED_BY_LOCK(m_lock);
    std::optional<uint64_t> m_size WTF_GUARDED_BY_LOCK(m_lock);
    uint64_t m_readPosition WTF_GUARDED_BY_LOCK(m_lock) { 0 };
    bool m_responded WTF_GUARDED_BY_LOCK(m_lock) { false };
    bool m_failed WTF_GUARDED_BY_LOCK(m_lock) { false };
    bool m_schedulePosted WTF_GUARDED_BY_LOCK(m_lock) { false };
    bool m_stopping WTF_GUARDED_BY_LOCK(m_lock) { false };
    std::optional<MediaTime> m_seekTime WTF_GUARDED_BY_LOCK(m_lock); // a seek for the demuxer
    unsigned m_seekId WTF_GUARDED_BY_LOCK(m_lock) { 0 };
    unsigned m_seeking WTF_GUARDED_BY_LOCK(m_lock) { 0 }; // the demuxer's seek in progress
    std::atomic<bool> m_interrupted { false }; // a seek or stop waits
    State m_state WTF_GUARDED_BY_LOCK(m_lock);
    // By the bit rate of the file's start: the media tells better.
    bool m_durationEstimated WTF_GUARDED_BY_LOCK(m_lock) { false };
    Vector<Ref<MediaRendererSOS2::Track>> m_tracks WTF_GUARDED_BY_LOCK(m_lock); // once metadata is there
    Vector<Stream> m_streams; // the demuxer's; set before m_state.metadata
    std::optional<int64_t> m_seekTarget; // microseconds: samples before only decode
    MediaTime m_reportedEnd { MediaTime::invalidTime() }; // m_state.end as last posted
};

} // namespace WebCore
