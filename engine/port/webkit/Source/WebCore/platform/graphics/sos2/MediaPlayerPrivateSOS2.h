#pragma once

#include "MediaFileSOS2.h"
#include "MediaPlayerPrivate.h"
#include "MediaRendererSOS2.h"
#include "PlatformTimeRanges.h"
#include "URLKeepingBlobAlive.h"
#include <wtf/RefCounted.h>
#include <wtf/RunLoop.h>
#include <wtf/WeakPtr.h>

namespace WebCore {

class MediaSourcePrivateSOS2;

// SOS2's media engine: Media Source Extensions with fragmented MP4, H.264
// video and AAC audio (what YouTube and most streaming sites send a browser
// without VP9), and media files (MediaFileSOS2: MP4, WebM, Ogg, MP3, WAV,
// FLAC and AAC), decoded with FFmpeg (MediaRendererSOS2).
class MediaPlayerPrivateSOS2 final
    : public MediaPlayerPrivateInterface
    , public RefCounted<MediaPlayerPrivateSOS2>
    , public CanMakeWeakPtr<MediaPlayerPrivateSOS2> {
public:
    void ref() const final { RefCounted::ref(); }
    void deref() const final { RefCounted::deref(); }

    explicit MediaPlayerPrivateSOS2(MediaPlayer&);
    ~MediaPlayerPrivateSOS2();

    static void registerMediaEngine(MediaEngineRegistrar);
    static void getSupportedTypes(HashSet<String>&);
    static MediaPlayer::SupportsType supportsType(PlatformMediaDecodingType, const ContentType&);
    // A video that would be noticed waits for memory that the rest of the page
    // has.
    static bool isMemoryWanted();

    constexpr MediaPlayerType mediaPlayerType() const final { return MediaPlayerType::SOS2; }

    MediaRendererSOS2& renderer() { return m_renderer; }
    void durationChanged();
    void activeSourceBuffersChanged();

private:
    void load(const URL&, const LoadOptions&) final;
    void load(const URL&, const LoadOptions&, MediaSourcePrivateClient&) final;
    void setPreload(MediaPlayer::Preload) final;
    void prepareToPlay() final;
    void cancelLoad() final;
    void play() final;
    void pause() final;
    FloatSize naturalSize() const final { return m_renderer->naturalSize(); }
    bool hasVideo() const final;
    bool hasAudio() const final;
    void setPageIsVisible(bool) final { }
    MediaTime duration() const final;
    MediaTime currentTime() const final;
    bool timeIsProgressing() const final;
    Ref<MediaTimePromise> seekToTarget(const SeekTarget&) final;
    bool paused() const final { return !m_playing; }
    void setVolume(float) final;
    void setMuted(bool) final;
    MediaPlayer::NetworkState networkState() const final { return m_networkState; }
    MediaPlayer::ReadyState readyState() const final;
    void readyStateFromMediaSourceChanged() final;
    void characteristicsFromMediaSourceChanged() final;
    void mediaSourceHasRetrievedAllData() final;
    MediaTime maxTimeSeekable() const final;
    const PlatformTimeRanges& buffered() const final;
    bool didLoadingProgress() const final;
    size_t extraMemoryCost() const final;
    void setBufferingPolicy(MediaPlayer::BufferingPolicy) final;
    void setViewportVisibility(ViewportVisibility) final;
    void setPresentationSize(const IntSize&) final;
    void paint(GraphicsContext&, const FloatRect&) final;
    bool supportsAcceleratedRendering() const final;
    RefPtr<NativeImage> nativeImageForCurrentTime() final { return m_renderer->currentFrame(); }
    bool hasAvailableVideoFrame() const final { return !!m_renderer->currentFrame(); }
    RefPtr<VideoFrame> videoFrameForCurrentTime() final;
    std::optional<VideoFrameMetadata> videoFrameMetadata() final;
    void startVideoFrameMetadataGathering() final { m_metadataFrames = m_renderer->shownFrames(); }
    void stopVideoFrameMetadataGathering() final { m_metadataFrames.reset(); }
    bool didPassCORSAccessCheck() const final { return m_fileState.passedAccessControlCheck; }
    DestinationColorSpace colorSpace() final;
    std::optional<VideoPlaybackQualityMetrics> videoPlaybackQualityMetrics() final;

    void startTicks();
    void tick();
    void makeRoom();
    static bool restPaused();
    static void returnExtraThreads();
    bool mayRest(bool paused) const;
    bool isNoticed() const;
    void rest();
    void wake();
    void wakeForFrame();
    bool reachedEnd() const;
    bool allEnqueued() const;
    void startFile();
    void stopFile();
    void fileChanged();
    MediaPlayer::ReadyState fileReadyState() const;
    void updateRendererClock();
    void setNetworkState(MediaPlayer::NetworkState);

    ThreadSafeWeakPtr<MediaPlayer> m_player;
    const Ref<MediaRendererSOS2> m_renderer;
    RefPtr<MediaSourcePrivateSOS2> m_mediaSource;
    RefPtr<MediaFileSOS2> m_file;
    // The file's, kept while preload is none. The page may revoke a blob's once
    // it loaded, but the file still reads parts of it.
    URLKeepingBlobAlive m_url;
    MediaFileSOS2::State m_fileState; // as fileChanged() last read it
    MediaPlayer::ReadyState m_fileReadyState { MediaPlayer::ReadyState::HaveNothing };
    MediaPlayer::Preload m_preload { MediaPlayer::Preload::Auto };
    bool m_delayingLoad { false };
    mutable uint64_t m_receivedBytes { 0 }; // as didLoadingProgress() last saw
    RunLoop::Timer m_threadsTimer; // startFile() again: it found no room for its threads
    unsigned m_threadsAttempts { 0 };
    RunLoop::Timer m_timer;
    std::optional<SeekTarget> m_pendingSeek;
    std::optional<MediaTimePromise::AutoRejectProducer> m_seekPromise; // m_pendingSeek's
    unsigned m_seeks { 0 }; // seeks started: the latest owns m_pendingSeek
    MediaPlayer::NetworkState m_networkState { MediaPlayer::NetworkState::Empty };
    FloatSize m_naturalSize; // as sizeChanged() last reported it
    mutable PlatformTimeRanges m_buffered;
    mutable MediaTime m_bufferedEnd;
    bool m_playing { false };
    bool m_ended { false };
    bool m_pausedAtEnd { false }; // by WebCore, before tick() saw the end
    bool m_rendererRunning { false }; // as updateRendererClock last set it
    bool m_waitingForFrame { true }; // no frame shown since loading or seeking
    bool m_inView { false };
    MonotonicTime m_drawnTime; // when the page last drew its frame, as on a canvas
    bool m_resting { false }; // without decoders, which a seek opens again
    MonotonicTime m_shortSince; // makeRoom() found too little since then
    bool m_woken { false }; // by wake(), since the page's last seek
    unsigned m_shownFrames { 0 }; // the renderer's count as tick() last saw it
    std::optional<unsigned> m_metadataFrames; // ... as videoFrameMetadata() last reported, while the page waits for more
};

} // namespace WebCore

SPECIALIZE_TYPE_TRAITS_BEGIN(WebCore::MediaPlayerPrivateSOS2)
static bool isType(const WebCore::MediaPlayerPrivateInterface& player) { return player.mediaPlayerType() == WebCore::MediaPlayerType::SOS2; }
SPECIALIZE_TYPE_TRAITS_END()
