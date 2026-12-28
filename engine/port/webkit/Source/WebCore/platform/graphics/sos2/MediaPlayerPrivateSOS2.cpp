#include "config.h"
#include "MediaPlayerPrivateSOS2.h"

#include "ContentType.h"
#include "DestinationColorSpace.h"
#include "FFmpegSOS2.h"
#include "GraphicsContext.h"
#include "GraphicsContextStateSaver.h"
#include "PlatformMediaCapabilitiesDecodingInfo.h"
#include "PlatformMediaDecodingConfiguration.h"
#include "PlatformMediaDecodingType.h"
#include "PlatformMediaEngineConfigurationFactory.h"
#include "MediaSourcePrivateClient.h"
#include "MediaSourcePrivateSOS2.h"
#include "VideoFrameMetadata.h"
#include "VideoFrameSOS2.h"
#include "VideoPlaybackQualityMetrics.h"
#include <wtf/ASCIICType.h>
#include <wtf/ListHashSet.h>
#include <wtf/NativePromise.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/text/StringToIntegerConversion.h>

namespace WebCore {

namespace {

// Pages asking about faster video than this, or larger than the renderer's
// limits, are told it is unsupported.
constexpr double maximumFramerate = 30;
constexpr Seconds frameInterval = 16_ms;
// A file waits at least five seconds for others to give back enough threads.
constexpr Seconds threadsInterval = 100_ms;
constexpr unsigned maximumThreadsAttempts = 50;

bool supportedCodec(StringView codec, bool audioOnly)
{
    if (equalLettersIgnoringASCIICase(codec, "avc1"_s) || equalLettersIgnoringASCIICase(codec, "avc3"_s))
        return !audioOnly;
    if (codec.startsWithIgnoringASCIICase("avc1."_s) || codec.startsWithIgnoringASCIICase("avc3."_s)) {
        // The 8-bit 4:2:0 profiles: Baseline, Main, Extended and High.
        if (audioOnly || codec.length() != 11)
            return false;
        for (unsigned i = 5; i < codec.length(); ++i) {
            if (!isASCIIHexDigit(codec[i]))
                return false;
        }
        auto profile = toASCIIHexValue(codec[5], codec[6]);
        return profile == 66 || profile == 77 || profile == 88 || profile == 100;
    }
    // AAC-LC, HE-AAC and HE-AACv2.
    return equalLettersIgnoringASCIICase(codec, "mp4a.40.2"_s)
        || equalLettersIgnoringASCIICase(codec, "mp4a.40.5"_s) || equalLettersIgnoringASCIICase(codec, "mp4a.40.29"_s);
}

// The containers FFmpeg demuxes here, by the types pages give them. Ogg's
// video, Theora, has no decoder here, and what a WebM file may hold has none
// on ARM32 (engine/libraries.py): a page that hears of those types
// anyway would play their sound alone, in place of the file it has besides.
enum class Container : uint8_t { MP4, WebM, Ogg, WAV, MP3, AAC, FLAC };
struct FileType {
    ASCIILiteral name;
    Container container;
};
constexpr FileType fileTypes[] = {
    { "video/mp4"_s, Container::MP4 }, { "audio/mp4"_s, Container::MP4 }, { "audio/x-m4a"_s, Container::MP4 },
    { "video/x-m4v"_s, Container::MP4 }, { "video/quicktime"_s, Container::MP4 },
    { "video/webm"_s, Container::WebM }, { "audio/webm"_s, Container::WebM },
    { "video/x-matroska"_s, Container::WebM }, { "audio/x-matroska"_s, Container::WebM },
    { "audio/ogg"_s, Container::Ogg }, { "application/ogg"_s, Container::Ogg },
    { "audio/wav"_s, Container::WAV }, { "audio/x-wav"_s, Container::WAV }, { "audio/wave"_s, Container::WAV },
    { "audio/mpeg"_s, Container::MP3 }, { "audio/mp3"_s, Container::MP3 },
    { "audio/aac"_s, Container::AAC }, { "audio/x-aac"_s, Container::AAC }, { "audio/aacp"_s, Container::AAC },
    { "audio/flac"_s, Container::FLAC }, { "audio/x-flac"_s, Container::FLAC },
};

bool fileTypeSupported(const FileType& type)
{
    return type.name != "video/webm"_s || avcodec_find_decoder(AV_CODEC_ID_VP8) || avcodec_find_decoder(AV_CODEC_ID_VP9);
}

// What FFmpeg decodes here (MediaRendererSOS2's build of it), in a file.
bool fileCodecSupported(Container container, StringView codec, bool audioOnly)
{
    auto is = [&](ASCIILiteral name) {
        return equalIgnoringASCIICase(codec, name);
    };
    bool mp4 = container == Container::MP4;
    bool webm = container == Container::WebM;
    bool ogg = container == Container::Ogg;
    if (codec.startsWithIgnoringASCIICase("avc1"_s) || codec.startsWithIgnoringASCIICase("avc3"_s))
        return mp4 && supportedCodec(codec, audioOnly);
    if (is("vp8"_s) || is("vp8.0"_s))
        return webm && !audioOnly && avcodec_find_decoder(AV_CODEC_ID_VP8);
    if (is("vp9"_s) || is("vp9.0"_s) || codec.startsWithIgnoringASCIICase("vp09."_s))
        return (webm || mp4) && !audioOnly && avcodec_find_decoder(AV_CODEC_ID_VP9);
    if (is("mp4a.40.2"_s) || is("mp4a.40.02"_s) || is("mp4a.40.5"_s) || is("mp4a.40.05"_s) || is("mp4a.40.29"_s))
        return mp4 || container == Container::AAC;
    if (is("mp3"_s) || is("mp4a.69"_s) || is("mp4a.6b"_s) || is("mp4a.40.34"_s))
        return mp4 || container == Container::MP3;
    if (is("opus"_s))
        return mp4 || webm || ogg;
    if (is("vorbis"_s))
        return webm || ogg;
    if (is("flac"_s))
        return mp4 || ogg || container == Container::FLAC;
    // WAVE format tags: PCM, float, A-law and mu-law.
    if (is("1"_s) || is("3"_s) || is("6"_s) || is("7"_s))
        return container == Container::WAV;
    return false;
}

MediaPlayer::SupportsType supportsFile(const ContentType& type)
{
    auto container = type.containerType();
    auto found = std::ranges::find_if(fileTypes, [&](auto& fileType) {
        return equalIgnoringASCIICase(container, fileType.name);
    });
    if (found == std::end(fileTypes) || !fileTypeSupported(*found))
        return MediaPlayer::SupportsType::IsNotSupported;
    auto codecs = type.codecs();
    if (codecs.isEmpty())
        return MediaPlayer::SupportsType::MayBeSupported;
    bool audioOnly = container.startsWithIgnoringASCIICase("audio/"_s);
    for (auto& codec : codecs) {
        if (!fileCodecSupported(found->container, codec, audioOnly))
            return MediaPlayer::SupportsType::IsNotSupported;
    }
    return MediaPlayer::SupportsType::IsSupported;
}

bool withinLimits(unsigned width, unsigned height, double framerate)
{
    return std::max(width, height) <= MediaRendererSOS2::maximumLongSide && std::min(width, height) <= MediaRendererSOS2::maximumShortSide
        && framerate <= maximumFramerate;
}

// navigator.mediaCapabilities answers as MediaSource.isTypeSupported and
// canPlayType do.
void decodingConfiguration(PlatformMediaDecodingConfiguration&& configuration, PlatformMediaEngineConfigurationFactory::DecodingConfigurationCallback&& callback)
{
    auto type = configuration.type;
    auto supports = [type](const String& contentType) {
        return MediaPlayerPrivateSOS2::supportsType(type, ContentType(contentType)) != MediaPlayer::SupportsType::IsNotSupported;
    };
    bool supported = type == PlatformMediaDecodingType::MediaSource || type == PlatformMediaDecodingType::FileOrHLS;
    if (configuration.video) {
        auto& video = *configuration.video;
        supported = supported && supports(video.contentType) && withinLimits(video.width, video.height, video.framerate);
    }
    if (configuration.audio)
        supported = supported && supports(configuration.audio->contentType);
    PlatformMediaCapabilitiesDecodingInfo info;
    info.supported = supported;
    info.smooth = supported;
    info.configuration = WTF::move(configuration);
    callback(WTF::move(info));
}

// In the order they last began or ended to play or seek.
ListHashSet<MediaPlayerPrivateSOS2*>& allPlayers()
{
    static NeverDestroyed<ListHashSet<MediaPlayerPrivateSOS2*>> players;
    return players;
}

MonotonicTime lastShortage; // when makeRoom() last found too little

class MediaPlayerFactorySOS2 final : public MediaPlayerFactory {
    WTF_MAKE_TZONE_ALLOCATED_INLINE(MediaPlayerFactorySOS2);
    WTF_OVERRIDE_DELETE_FOR_CHECKED_PTR(MediaPlayerFactorySOS2);
private:
    MediaPlayerEnums::MediaEngineIdentifier identifier() const final { return MediaPlayerEnums::MediaEngineIdentifier::SOS2; }
    Ref<MediaPlayerPrivateInterface> createMediaEnginePlayer(MediaPlayer& player) const final { return adoptRef(*new MediaPlayerPrivateSOS2(player)); }
    void getSupportedTypes(HashSet<String>& types) const final { MediaPlayerPrivateSOS2::getSupportedTypes(types); }
    MediaPlayer::SupportsType supportsTypeAndCodecs(const MediaEngineSupportParameters& parameters) const final { return MediaPlayerPrivateSOS2::supportsType(parameters.platformType, parameters.type); }
};

} // namespace

void MediaPlayerPrivateSOS2::registerMediaEngine(MediaEngineRegistrar registrar)
{
    registrar(makeUnique<MediaPlayerFactorySOS2>());
    static bool installed;
    if (!std::exchange(installed, true))
        PlatformMediaEngineConfigurationFactory::installFactory({ decodingConfiguration, nullptr });
}

void MediaPlayerPrivateSOS2::getSupportedTypes(HashSet<String>& types)
{
    for (auto& fileType : fileTypes) {
        if (fileTypeSupported(fileType))
            types.add(fileType.name);
    }
}

MediaPlayer::SupportsType MediaPlayerPrivateSOS2::supportsType(PlatformMediaDecodingType platformType, const ContentType& type)
{
    if (platformType != PlatformMediaDecodingType::MediaSource)
        return supportsFile(type);
    auto container = type.containerType();
    bool audioOnly = equalLettersIgnoringASCIICase(container, "audio/mp4"_s);
    if (!audioOnly && !equalLettersIgnoringASCIICase(container, "video/mp4"_s))
        return MediaPlayer::SupportsType::IsNotSupported;
    auto dimension = [&](ASCIILiteral name) {
        return parseInteger<unsigned>(type.parameter(name)).value_or(0);
    };
    if (!withinLimits(dimension("width"_s), dimension("height"_s), type.parameter("framerate"_s).toDouble()))
        return MediaPlayer::SupportsType::IsNotSupported;
    auto codecs = type.codecs();
    if (codecs.isEmpty())
        return MediaPlayer::SupportsType::MayBeSupported;
    for (auto& codec : codecs) {
        if (!supportedCodec(codec, audioOnly))
            return MediaPlayer::SupportsType::IsNotSupported;
    }
    return MediaPlayer::SupportsType::IsSupported;
}

MediaPlayerPrivateSOS2::MediaPlayerPrivateSOS2(MediaPlayer& player)
    : m_player(player)
    , m_renderer(MediaRendererSOS2::create())
    , m_threadsTimer(RunLoop::mainSingleton(), "MediaPlayerPrivateSOS2::ThreadsTimer"_s, this, &MediaPlayerPrivateSOS2::startFile)
    , m_timer(RunLoop::mainSingleton(), "MediaPlayerPrivateSOS2::Timer"_s, this, &MediaPlayerPrivateSOS2::tick)
{
    // The player tells only of changes, and the page may have laid the video
    // out before this engine was chosen.
    setPresentationSize(player.presentationSize());
}

MediaPlayerPrivateSOS2::~MediaPlayerPrivateSOS2()
{
    m_timer.stop();
    stopFile();
    m_renderer->shutdown();
}

// A media file. With preload none it loads once the element plays (as
// GStreamer's player does).
void MediaPlayerPrivateSOS2::load(const URL& url, const LoadOptions&)
{
    stopFile();
    m_url = url;
    m_delayingLoad = m_preload == MediaPlayer::Preload::None;
    if (m_delayingLoad)
        setNetworkState(MediaPlayer::NetworkState::Idle);
    else
        startFile();
}

void MediaPlayerPrivateSOS2::setPreload(MediaPlayer::Preload preload)
{
    m_preload = preload;
    if (m_delayingLoad && preload != MediaPlayer::Preload::None)
        startFile();
}

void MediaPlayerPrivateSOS2::prepareToPlay()
{
    setPreload(MediaPlayer::Preload::Auto);
}

void MediaPlayerPrivateSOS2::startFile()
{
    RefPtr player = m_player.get();
    if (!player)
        return;
    Ref protectedThis { *this };
    m_delayingLoad = false;
    returnExtraThreads();
    auto threads = MediaThreadsSOS2::take(MediaFileSOS2::threadCount);
    if (threads) {
        m_file = MediaFileSOS2::create(m_renderer, [weakThis = WeakPtr { *this }] {
            if (RefPtr protectedThis = weakThis.get())
                protectedThis->fileChanged();
        });
        m_file->load(player->mediaResourceLoader(), m_url, WTF::move(*threads));
    } else if (++m_threadsAttempts < maximumThreadsAttempts)
        m_threadsTimer.startOneShot(threadsInterval);
    else {
        setNetworkState(MediaPlayer::NetworkState::FormatError);
        return;
    }
    setNetworkState(MediaPlayer::NetworkState::Loading);
}

void MediaPlayerPrivateSOS2::stopFile()
{
    allPlayers().remove(this);
    m_resting = false;
    if (RefPtr file = std::exchange(m_file, nullptr))
        file->stop();
    m_threadsTimer.stop();
    m_threadsAttempts = 0;
    m_fileState = { };
    m_fileReadyState = MediaPlayer::ReadyState::HaveNothing;
    m_delayingLoad = false;
}

// The file's demuxer, download or tracks moved on; also at each tick.
void MediaPlayerPrivateSOS2::fileChanged()
{
    RefPtr player = m_player.get();
    if (!player || !m_file)
        return;
    // The element may cancel the load from its callbacks.
    Ref protectedThis { *this };
    RefPtr file = m_file;
    auto previous = std::exchange(m_fileState, file->state());
    auto& state = m_fileState;
    if (state.error != MediaFileSOS2::Error::None) {
        m_timer.stop();
        m_renderer->pause();
        m_rendererRunning = false;
        setNetworkState(state.error == MediaFileSOS2::Error::Network ? MediaPlayer::NetworkState::NetworkError : MediaPlayer::NetworkState::FormatError);
        return;
    }
    if (state.metadata && !previous.metadata) {
        // The first frame shows while paused as well.
        startTicks();
        player->characteristicChanged();
    } else if (state.duration != previous.duration)
        player->durationChanged();
    if (m_file != file)
        return;
    if (m_pendingSeek && state.seeked == m_seeks) {
        auto time = m_pendingSeek->time;
        m_pendingSeek.reset();
        m_waitingForFrame = true;
        startTicks();
        // The element ends the seek here (seeking false, the cues at the new
        // time, seeked) and hears of the new time's data (canplay) after,
        // as in other browsers: a seek that a canplay handler started before
        // the end skipped the cue update.
        if (auto promise = std::exchange(m_seekPromise, std::nullopt))
            promise->resolve(time);
    }
    auto readyState = fileReadyState();
    bool readyStateChanged = std::exchange(m_fileReadyState, readyState) != readyState;
    updateRendererClock();
    if (readyStateChanged)
        player->readyStateChanged();
    if (m_file != file)
        return;
    // It loads until enough is there to play, though all of the file may be:
    // WebKit collects an element that neither loads nor plays once no script
    // holds it, and one with autoplay would never start.
    if (m_networkState == MediaPlayer::NetworkState::Loading && m_fileReadyState < MediaPlayer::ReadyState::HaveEnoughData)
        return;
    setNetworkState(state.complete ? MediaPlayer::NetworkState::Loaded : state.loading ? MediaPlayer::NetworkState::Loading : MediaPlayer::NetworkState::Idle);
}

// Video's first frame has to show (pages draw it once data is there), unless
// none is near; then enough media is there once a queue is full, the end is
// enqueued or a second is ahead of the clock.
MediaPlayer::ReadyState MediaPlayerPrivateSOS2::fileReadyState() const
{
    auto& state = m_fileState;
    if (!state.metadata)
        return MediaPlayer::ReadyState::HaveNothing;
    // At rest, nothing more comes, and it goes on once it plays: what waits
    // for enough, as autoplay does, need not wait longer.
    if (m_resting)
        return MediaPlayer::ReadyState::HaveEnoughData;
    // One that wakes keeps its frame until the next, for the page to draw.
    auto least = m_woken && m_renderer->currentFrame() ? MediaPlayer::ReadyState::HaveCurrentData : MediaPlayer::ReadyState::HaveMetadata;
    if (m_pendingSeek || state.seeked != m_seeks || (m_renderer->hasVideo() && !m_renderer->currentFrame() && !m_renderer->pictureMissing()))
        return least;
    if (state.atEnd || state.full)
        return MediaPlayer::ReadyState::HaveEnoughData;
    if (!state.end.isValid())
        return least;
    auto ahead = state.end - currentTime();
    if (ahead >= MediaTime(1, 1))
        return MediaPlayer::ReadyState::HaveEnoughData;
    if (ahead >= MediaTime(1, 4))
        return MediaPlayer::ReadyState::HaveFutureData;
    return ahead > MediaTime::zeroTime() ? MediaPlayer::ReadyState::HaveCurrentData : least;
}

void MediaPlayerPrivateSOS2::load(const URL&, const LoadOptions&, MediaSourcePrivateClient& client)
{
    if (RefPtr mediaSource = downcast<MediaSourcePrivateSOS2>(client.mediaSourcePrivate())) {
        mediaSource->setPlayer(this);
        m_mediaSource = WTF::move(mediaSource);
        client.reOpen();
    } else
        m_mediaSource = MediaSourcePrivateSOS2::create(*this, client);
    returnExtraThreads();
    startTicks();
}

void MediaPlayerPrivateSOS2::cancelLoad()
{
    stopFile();
}

void MediaPlayerPrivateSOS2::play()
{
    m_playing = true;
    m_ended = false;
    m_pausedAtEnd = false;
    if (m_resting)
        wake();
    updateRendererClock();
    startTicks();
}

// WebCore pauses the player itself once it reads the time at the end, as
// the media source's ready state drops there, which can come before tick()
// sees the end: the next tick reports it all the same, or ended never fires.
void MediaPlayerPrivateSOS2::pause()
{
    m_pausedAtEnd = m_playing && reachedEnd();
    m_playing = false;
    updateRendererClock();
}

// The renderer's clock runs while the element plays and media is there: it
// stops where the buffered media runs out (WebCore then fires waiting), at
// the end, while seeking and without decoders, and goes on as media arrives,
// after a loop's seek back to the start as well.
void MediaPlayerPrivateSOS2::updateRendererClock()
{
    bool media = (m_mediaSource || m_file) && (allEnqueued() || readyState() >= MediaPlayer::ReadyState::HaveFutureData);
    bool running = m_playing && !m_ended && !m_pendingSeek && !m_resting && !m_renderer->waitsForMemory() && media;
    if (std::exchange(m_rendererRunning, running) == running)
        return;
    if (running)
        m_renderer->play();
    else
        m_renderer->pause();
}

bool MediaPlayerPrivateSOS2::hasVideo() const
{
    if (m_mediaSource)
        return m_mediaSource->hasVideo();
    return m_fileState.metadata && m_renderer->hasVideo();
}

bool MediaPlayerPrivateSOS2::hasAudio() const
{
    if (m_mediaSource)
        return m_mediaSource->hasAudio();
    return m_fileState.metadata && m_renderer->hasAudio();
}

MediaTime MediaPlayerPrivateSOS2::duration() const
{
    if (m_mediaSource)
        return m_mediaSource->duration();
    return m_fileState.metadata ? m_fileState.duration : MediaTime::zeroTime();
}

// A file without a duration (a live stream) cannot seek.
MediaTime MediaPlayerPrivateSOS2::maxTimeSeekable() const
{
    auto duration = this->duration();
    return m_mediaSource || duration.isFinite() ? duration : MediaTime::zeroTime();
}

MediaTime MediaPlayerPrivateSOS2::currentTime() const
{
    if (m_pendingSeek)
        return m_pendingSeek->time;
    auto time = m_renderer->currentTime();
    auto duration = this->duration();
    return duration.isValid() && time > duration ? duration : time;
}

bool MediaPlayerPrivateSOS2::timeIsProgressing() const
{
    return m_playing && !m_pendingSeek && !m_ended && m_renderer->timeIsProgressing();
}

// The element finishes the seek as the promise settles, within resolve() or
// reject(); a newer seek cancels it (replacing the producer rejects it).
Ref<MediaTimePromise> MediaPlayerPrivateSOS2::seekToTarget(const SeekTarget& target)
{
    if (!m_mediaSource && !m_fileState.metadata)
        return MediaTimePromise::createAndReject(PlatformMediaError::Cancelled);
    m_pendingSeek = target;
    m_resting = false;
    m_woken = false;
    m_ended = false;
    m_pausedAtEnd = false;
    updateRendererClock();
    unsigned seek = ++m_seeks;
    m_seekPromise.emplace(PlatformMediaError::Cancelled, PromiseDispatchMode::RunSynchronouslyOnTarget);
    // The file's demuxer seeks the renderer and enqueues from the target;
    // fileChanged() ends the seek once it has, or once it finds no picture
    // there, which only the ticks see.
    if (!m_mediaSource) {
        m_file->seek(target.time, seek);
        startTicks();
        return *m_seekPromise;
    }
    m_mediaSource->waitForTarget(target)->whenSettled(RunLoop::currentSingleton(), [weakThis = WeakPtr { *this }, seek](auto&& result) {
        RefPtr protectedThis = weakThis.get();
        if (!protectedThis || protectedThis->m_seeks != seek)
            return;
        // A source that closes or goes away ends the seek where the clock is.
        if (!result) {
            protectedThis->m_pendingSeek.reset();
            protectedThis->updateRendererClock();
            if (auto promise = std::exchange(protectedThis->m_seekPromise, std::nullopt))
                promise->reject(result.error());
            return;
        }
        auto time = *result;
        protectedThis->m_renderer->seek(time);
        // The source buffers enqueue their samples from the new time again;
        // the seek ends once they have.
        auto finish = [weakThis, seek, time] {
            RefPtr protectedThis = weakThis.get();
            if (!protectedThis || protectedThis->m_seeks != seek)
                return;
            protectedThis->m_pendingSeek.reset();
            protectedThis->updateRendererClock();
            protectedThis->m_waitingForFrame = true;
            protectedThis->startTicks();
            if (auto promise = std::exchange(protectedThis->m_seekPromise, std::nullopt))
                promise->resolve(time);
        };
        if (RefPtr mediaSource = protectedThis->m_mediaSource)
            mediaSource->reenqueueMediaForTime(time)->whenSettled(RunLoop::currentSingleton(), [finish = WTF::move(finish)](auto&&) { finish(); });
        else
            finish();
    });
    return *m_seekPromise;
}

void MediaPlayerPrivateSOS2::setVolume(float volume)
{
    m_renderer->setVolume(volume);
}

void MediaPlayerPrivateSOS2::setMuted(bool muted)
{
    m_renderer->setMuted(muted);
}

MediaPlayer::ReadyState MediaPlayerPrivateSOS2::readyState() const
{
    return m_mediaSource ? m_mediaSource->mediaPlayerReadyState() : m_fileReadyState;
}

void MediaPlayerPrivateSOS2::readyStateFromMediaSourceChanged()
{
    updateRendererClock();
    if (RefPtr player = m_player.get())
        player->readyStateChanged();
}

void MediaPlayerPrivateSOS2::characteristicsFromMediaSourceChanged()
{
    // Video that arrives after loading or seeking (with its init segment) has
    // a first frame for tick() to show, even while paused.
    if (m_waitingForFrame && hasVideo() && !m_timer.isActive())
        startTicks();
    if (RefPtr player = m_player.get())
        player->characteristicChanged();
}

void MediaPlayerPrivateSOS2::mediaSourceHasRetrievedAllData()
{
    updateRendererClock();
    setNetworkState(MediaPlayer::NetworkState::Loaded);
}

void MediaPlayerPrivateSOS2::durationChanged()
{
    if (RefPtr player = m_player.get())
        player->durationChanged();
}

void MediaPlayerPrivateSOS2::activeSourceBuffersChanged()
{
    if (RefPtr player = m_player.get())
        player->activeSourceBuffersChanged();
}

// A file's is what is enqueued since the last seek, or all of it once it is
// all cached.
const PlatformTimeRanges& MediaPlayerPrivateSOS2::buffered() const
{
    auto& state = m_fileState;
    if (m_mediaSource)
        m_buffered = m_mediaSource->buffered();
    else if (state.complete && state.duration.isFinite())
        m_buffered = PlatformTimeRanges(MediaTime::zeroTime(), state.duration);
    else if (state.end.isValid() && state.end > state.start)
        m_buffered = PlatformTimeRanges(state.start, state.end);
    else
        m_buffered = PlatformTimeRanges();
    return m_buffered;
}

bool MediaPlayerPrivateSOS2::didLoadingProgress() const
{
    if (!m_mediaSource) {
        uint64_t received = m_file ? m_file->state().received : 0;
        return std::exchange(m_receivedBytes, received) != received;
    }
    auto end = m_mediaSource->buffered().maximumBufferedTime();
    return std::exchange(m_bufferedEnd, end) != end;
}

// WebCore tells the garbage collector once a video leaves the page, or loads
// outside it, so that it frees those the page let go of before they fill its
// memory. Source buffers report their samples themselves.
size_t MediaPlayerPrivateSOS2::extraMemoryCost() const
{
    uint64_t bytes = m_renderer->memoryCost() + (m_file ? m_file->state().cached : 0);
    return std::min<uint64_t>(bytes, std::numeric_limits<size_t>::max());
}

void MediaPlayerPrivateSOS2::setPresentationSize(const IntSize& size)
{
    // In the page's CSS pixels: frames convert at its surface's, the device
    // scale factor's to each.
    float scale = 1;
    if (RefPtr player = m_player.get())
        scale = player->playerContentsScale();
    m_renderer->setOutputSize(roundedIntSize(FloatSize(size).scaled(scale)));
}

void MediaPlayerPrivateSOS2::paint(GraphicsContext& context, const FloatRect& rect)
{
    if (context.paintingDisabled())
        return;
    m_drawnTime = MonotonicTime::now();
    wakeForFrame();
    RefPtr frame = m_renderer->currentFrame();
    if (!frame)
        return;
    FloatRect source { { }, frame->size() };
    if (source.size() != rect.size()) {
        context.drawNativeImage(*frame, rect, source);
        return;
    }
    // A frame converted to the size painted (MediaRendererSOS2::frameSize)
    // is copied at whole pixels, never filtered.
    InterpolationQualityMaintainer nearest(context, InterpolationQuality::DoNotInterpolate);
    context.drawNativeImage(*frame, FloatRect { roundedIntPoint(rect.location()), rect.size() }, source);
}

// SOS2's compositor gives video a layer and draws the current frame into it
// (programs/browser/compositor.h).
bool MediaPlayerPrivateSOS2::supportsAcceleratedRendering() const
{
    return true;
}

DestinationColorSpace MediaPlayerPrivateSOS2::colorSpace()
{
    return DestinationColorSpace::SRGB();
}

// The frame shown, sharing its pixels (WebGL and WebCodecs take it).
RefPtr<VideoFrame> MediaPlayerPrivateSOS2::videoFrameForCurrentTime()
{
    m_drawnTime = MonotonicTime::now();
    wakeForFrame();
    RefPtr frame = m_renderer->currentFrame();
    if (!frame)
        return nullptr;
    return VideoFrameSOS2::create(PlatformImagePtr { frame->platformImage() }, m_renderer->currentFrameTime());
}

// requestVideoFrameCallback: once for each frame shown, at the rendering
// update after it.
std::optional<VideoFrameMetadata> MediaPlayerPrivateSOS2::videoFrameMetadata()
{
    unsigned shown = m_renderer->shownFrames();
    if (std::exchange(m_metadataFrames, shown) == shown)
        return std::nullopt;
    auto size = m_renderer->naturalSize();
    double now = MonotonicTime::now().secondsSinceEpoch().seconds();
    VideoFrameMetadata metadata;
    metadata.presentationTime = now;
    metadata.expectedDisplayTime = now;
    metadata.width = size.width();
    metadata.height = size.height();
    metadata.mediaTime = m_renderer->currentFrameTime().toDouble();
    metadata.presentedFrames = shown;
    return metadata;
}

std::optional<VideoPlaybackQualityMetrics> MediaPlayerPrivateSOS2::videoPlaybackQualityMetrics()
{
    unsigned dropped = m_renderer->droppedFrames();
    return VideoPlaybackQualityMetrics { m_renderer->shownFrames() + dropped, dropped, 0, 0, 0 };
}

void MediaPlayerPrivateSOS2::setNetworkState(MediaPlayer::NetworkState state)
{
    if (std::exchange(m_networkState, state) == state)
        return;
    if (RefPtr player = m_player.get())
        player->networkStateChanged();
}

void MediaPlayerPrivateSOS2::startTicks()
{
    allPlayers().appendOrMoveToLast(this);
    m_timer.startRepeating(frameInterval);
}

// Paused videos rest until its pictures have the memory they need, then those
// that play unnoticed: for one not noticed either, only those that began before.
void MediaPlayerPrivateSOS2::makeRoom()
{
    for (bool paused : { true, false }) {
        for (auto* player : allPlayers()) {
            if (m_renderer->takeMemory(MediaRendererSOS2::Memory::Needed)) {
                m_shortSince = { };
                return;
            }
            if (player == this && !paused && !isNoticed())
                break;
            if (player != this && player->mayRest(paused))
                player->rest();
        }
    }
    lastShortage = MonotonicTime::now();
    if (!m_shortSince)
        m_shortSince = lastShortage;
    // By then the browser freed what the rest of the page can do without.
    if (lastShortage - m_shortSince > 1_s)
        m_renderer->takeMemory(MediaRendererSOS2::Memory::Alone);
}

// The one that has been paused the longest.
bool MediaPlayerPrivateSOS2::restPaused()
{
    for (auto* player : allPlayers()) {
        if (player->mayRest(true)) {
            player->rest();
            return true;
        }
    }
    return false;
}

// With few threads left for the players that start, a paused video rests, or
// else one that plays unnoticed. It goes on with a single one.
void MediaPlayerPrivateSOS2::returnExtraThreads()
{
    if (!MediaThreadsSOS2::areFew())
        return;
    for (bool paused : { true, false }) {
        for (auto* player : allPlayers()) {
            if (player->m_renderer->hasExtraThreads() && player->mayRest(paused)) {
                player->rest();
                return;
            }
        }
    }
}

bool MediaPlayerPrivateSOS2::isMemoryWanted()
{
    for (auto* player : allPlayers()) {
        if (player->m_renderer->waitsForMemory() && player->isNoticed())
            return MediaRendererSOS2::isShareReduced();
    }
    return false;
}

bool MediaPlayerPrivateSOS2::mayRest(bool paused) const
{
    if (m_resting || m_pendingSeek || !hasVideo() || paused == m_timer.isActive())
        return false;
    // One that waits for its first frame has none to show; one that wakes does.
    return paused || ((!m_waitingForFrame || m_woken) && !isNoticed());
}

bool MediaPlayerPrivateSOS2::isNoticed() const
{
    return m_inView || !m_renderer->isSilent() || MonotonicTime::now() - m_drawnTime < 2_s;
}

void MediaPlayerPrivateSOS2::rest()
{
    m_resting = true;
    m_waitingForFrame = false; // it has one, as mayRest() saw to
    updateRendererClock();
    m_renderer->rest(m_inView, m_playing);
    if (m_file)
        m_file->rest();
}

// Seeks to where it is, unknown to the page.
void MediaPlayerPrivateSOS2::wake()
{
    seekToTarget(SeekTarget { currentTime() });
    m_woken = true;
    m_shortSince = { };
    makeRoom();
}

// Short of memory, WebCore purges paused videos the page does not show.
void MediaPlayerPrivateSOS2::setBufferingPolicy(MediaPlayer::BufferingPolicy policy)
{
    if (policy == MediaPlayer::BufferingPolicy::PurgeResources && mayRest(true))
        rest();
}

void MediaPlayerPrivateSOS2::setViewportVisibility(ViewportVisibility visibility)
{
    // IntersectingViewport only means near it: WebCore loads videos from there.
    m_inView = visibility > ViewportVisibility::IntersectingViewport;
    if (m_inView)
        wakeForFrame();
}

// Paused after it went to rest, it has a small frame that no tick replaces.
void MediaPlayerPrivateSOS2::wakeForFrame()
{
    if (m_resting && !m_playing && m_renderer->currentFrameIsSmall())
        startTicks();
}

// At each display frame while playing, while a file seeks, or until a video's
// first frame after loading or seeking shows.
void MediaPlayerPrivateSOS2::tick()
{
    RefPtr player = m_player.get();
    if (!player)
        return;
    Ref protectedThis { *this };
    // Playing, it rests until it would be noticed, or there is memory that
    // neither another video nor the rest of the page lacks. Paused ones rest
    // before it does, and for it to go on. A page that waits for its next
    // frame may draw it then, so it needs what others only have to spare.
    auto use = m_metadataFrames ? MediaRendererSOS2::Memory::Needed : MediaRendererSOS2::Memory::Spare;
    if (m_resting) {
        if (isNoticed()) {
            if (m_playing || m_renderer->currentFrameIsSmall())
                wake();
        } else if (m_playing && MonotonicTime::now() - lastShortage > 1_s) {
            if (m_renderer->takeMemory(use))
                wake();
            else
                restPaused();
        }
    } else if (mayRest(false) && (m_renderer->waitsForMemory() || MediaRendererSOS2::isMemoryShort(use)) && !restPaused())
        rest();
    if (m_renderer->needsMemory())
        makeRoom();
    updateRendererClock();
    // The browser's video presenter may have shown frames as well.
    m_renderer->advance();
    if (unsigned shown = m_renderer->shownFrames(); shown != m_shownFrames) {
        m_shownFrames = shown;
        // A video in a compositing layer has its frames taken from there
        // (the browser's programs/browser/compositor.cpp): repainting the element for
        // each would composite the whole page each time, as the video
        // presenter draws them alone. The first after a load or a seek
        // repaints it, which shows the video in place of its poster.
        if (std::exchange(m_waitingForFrame, false) || !player->renderingCanBeAccelerated())
            player->repaint();
    }
    if (auto size = m_renderer->naturalSize(); size != m_naturalSize) {
        m_naturalSize = size;
        player->sizeChanged();
    }
    if (m_file)
        fileChanged();
    bool pausedAtEnd = std::exchange(m_pausedAtEnd, false);
    if ((m_playing || pausedAtEnd) && reachedEnd()) {
        m_ended = true;
        updateRendererClock();
        player->timeChanged();
    }
    // A source without video, or a file without a picture near, has no frame
    // to wait for.
    bool waiting = m_waitingForFrame && hasVideo();
    if (m_file)
        waiting = m_pendingSeek || (waiting && !m_renderer->pictureMissing());
    if ((!m_playing || m_ended) && !waiting) {
        m_timer.stop();
        allPlayers().appendOrMoveToLast(this);
    }
}

// The clock at the duration of a source that ended. Not while seeking: the
// renderer's clock is still where the seek left.
bool MediaPlayerPrivateSOS2::reachedEnd() const
{
    if (m_ended || m_pendingSeek || !allEnqueued())
        return false;
    auto duration = this->duration();
    return duration.isValid() && m_renderer->currentTime() >= duration;
}

// The media source ended, or the file's demuxer enqueued all to its end.
bool MediaPlayerPrivateSOS2::allEnqueued() const
{
    return m_mediaSource ? m_mediaSource->isEnded() : m_file && m_fileState.atEnd;
}

} // namespace WebCore
