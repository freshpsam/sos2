#include "config.h"
#include "MediaRendererSOS2.h"

#include "FFmpegSOS2.h"
#include "MediaSampleSOS2.h"
#include <bmalloc/mimalloc.h>
#include <climits>
#include <sos2.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wtf/MainThread.h>
#include <wtf/MathExtras.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/RunLoop.h>
#include <wtf/Seconds.h>

WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkColorSpace.h>
#include <skia/core/SkImage.h>
#include <skia/core/SkPixmap.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END

namespace WebCore {

namespace {

// Decoded frames waiting for the clock, and coded samples waiting for a
// decoder: about three seconds of video and four of AAC. Source buffers
// refill the queues on the main thread, which a page's scripts may hold for
// most of a second (YouTube's on the Nexus 5): shorter ones ran dry, and
// video stopped while sound went on. Samples share the source buffer's bytes.
constexpr size_t maximumFrames = 4;
// Those, the one on show and the next one.
constexpr size_t heldFrames = maximumFrames + 2;
constexpr size_t videoQueueLimit = 96;
constexpr size_t audioQueueLimit = 192;

// With a picture to keep to, sound more than a tenth of a second from its time
// goes there, after silence or without its start. A time further off than a
// queue of video lasts, at a frame a second, is wrong: the sound plays on.
constexpr int64_t audioTolerance = USER_AUDIO_RATE / 10;
constexpr int64_t maximumAudioGap = 100 * USER_AUDIO_RATE;

// For the pictures of all of a page's videos: tens of megabytes for each that
// decodes (memoryCost()), a frame for each that rests. Two fifths of its
// memory, USER_MEMORY_QUOTA pages of 4 KiB, and less where the rest of the
// page needs it: with under 64 MiB left the browser frees what it can
// (programs/browser/main.cpp). Videos that play unnoticed leave more, so that others may
// come into view: under 128 MiB they rest, and over 160 they go on. The only
// one that decodes may take more than that share, up to all that is left.
constexpr uint64_t memoryForPictures = uint64_t { USER_MEMORY_QUOTA } * 4 * KB / 5 * 2;
constexpr uint64_t leastLeft = 64 * MB;
constexpr uint64_t leastLeftUnnoticed = 128 * MB;
constexpr uint64_t leastLeftToGoOn = 160 * MB;
Lock memoryLock;
uint64_t memoryTaken WTF_GUARDED_BY_LOCK(memoryLock);
unsigned decodingVideos WTF_GUARDED_BY_LOCK(memoryLock);

// Pixels of the frame that a playing video keeps while it rests out of view:
// a megabyte, where frames as wide as the page take several.
constexpr float restingArea = 640 * 360;

// The pixels of decoded pictures and converted frames, megabytes each, are
// mappings of their own: the system gets them back whole, addresses too, of
// which a 32-bit page runs out first. The allocator would keep them. Where it
// has kept nearly all addresses since the page used more, they come from it.
std::atomic<size_t> memoryOfPixels;

uint8_t* allocatePixels(size_t bytes)
{
    void* pixels = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (pixels == MAP_FAILED)
        pixels = tryFastAlignedMalloc(64, bytes);
    if (!pixels)
        return nullptr;
    memoryOfPixels += bytes;
    return static_cast<uint8_t*>(pixels);
}

void freePixels(uint8_t* pixels, size_t bytes)
{
    memoryOfPixels -= bytes;
    if (mi_is_in_heap_region(pixels))
        fastFree(pixels);
    else
        munmap(pixels, bytes);
}

// What all of the page's videos may take, up to most, and leave it that much:
// of its quota, and those that play unnoticed also of the system's free
// memory, which the others get when the system parks pages that are not on
// screen.
uint64_t memoryForVideos(uint64_t left, uint64_t most = memoryForPictures) WTF_REQUIRES_LOCK(memoryLock)
{
    static MonotonicTime nextRead;
    static user_memory_info info;
    static uint64_t taken; // part of what the page has
    if (auto now = MonotonicTime::now(); now >= nextRead) {
        nextRead = now + 100_ms;
        taken = memoryOfPixels;
        if (sos2_memory_info(&info) < 0)
            info = { };
    }
    uint32_t pages = left <= leastLeft ? info.quota_pages - info.current_pages : info.available_pages;
    uint64_t all = uint64_t { pages } * info.page_size + taken;
    return std::min(most, all - std::min(all, left));
}

// As it takes long to clear new ones, as many converted frames stay to be used
// again as the videos that decode can hold.
struct FramePixels {
    uint8_t* data { nullptr };
    size_t size { 0 };
};

Vector<FramePixels>& spareFrames() WTF_REQUIRES_LOCK(memoryLock)
{
    static NeverDestroyed<Vector<FramePixels>> frames;
    return frames;
}

uint8_t* takeFrame(size_t bytes)
{
    FramePixels frame;
    {
        Locker locker { memoryLock };
        auto& spares = spareFrames();
        // With none of the size, a new one takes another's place.
        if (!spares.isEmpty()) {
            size_t index = spares.findIf([&](auto& spare) { return spare.size == bytes; });
            if (index == notFound)
                index = 0;
            frame = spares[index];
            spares.removeAt(index);
        }
    }
    if (frame.size == bytes)
        return frame.data;
    if (frame.data)
        freePixels(frame.data, frame.size);
    return allocatePixels(bytes);
}

void giveFrame(FramePixels frame)
{
    {
        Locker locker { memoryLock };
        auto& spares = spareFrames();
        if (spares.size() < decodingVideos * heldFrames) {
            spares.append(frame);
            return;
        }
    }
    freePixels(frame.data, frame.size);
}

// A second after a video stopped: until then, another may take its place. One
// stays for each video that decodes, whose others are in use, and one goes at
// each turn of the main thread, as each takes milliseconds.
void freeSpareFrames()
{
    FramePixels frame;
    {
        Locker locker { memoryLock };
        auto& spares = spareFrames();
        if (spares.size() <= decodingVideos)
            return;
        frame = spares.first();
        spares.removeAt(0);
    }
    freePixels(frame.data, frame.size);
    RunLoop::mainSingleton().dispatch(freeSpareFrames);
}

// The image of pixels from takeFrame(), which it gives back.
sk_sp<SkImage> imageOfFrame(uint8_t* pixels, size_t bytes, const SkImageInfo& info, size_t stride)
{
    auto image = SkImages::RasterFromPixmap(SkPixmap(info, pixels, stride), [](const void* pixels, void* bytes) {
        giveFrame({ static_cast<uint8_t*>(const_cast<void*>(pixels)), reinterpret_cast<size_t>(bytes) });
    }, reinterpret_cast<void*>(bytes));
    if (!image)
        giveFrame({ pixels, bytes });
    return image;
}

// The frame, where it is larger than size, at that size.
RefPtr<NativeImage> smallerFrame(NativeImage& frame, const IntSize& size)
{
    if (size.unclampedArea() >= frame.size().unclampedArea())
        return &frame;
    auto info = frame.platformImage()->imageInfo().makeWH(size.width(), size.height());
    size_t bytes = info.computeMinByteSize();
    auto* pixels = takeFrame(bytes);
    if (!pixels)
        return &frame;
    if (!frame.platformImage()->scalePixels(SkPixmap(info, pixels, info.minRowBytes()), SkSamplingOptions(SkFilterMode::kLinear))) {
        giveFrame({ pixels, bytes });
        return &frame;
    }
    if (auto smaller = NativeImage::create(imageOfFrame(pixels, bytes, info, info.minRowBytes())))
        return smaller;
    return &frame;
}

AVBufferRef* allocatePicture(size_t bytes)
{
    auto* pixels = allocatePixels(bytes);
    if (!pixels)
        return nullptr;
    auto* buffer = av_buffer_create(pixels, bytes, [](void* bytes, uint8_t* pixels) {
        freePixels(pixels, reinterpret_cast<size_t>(bytes));
    }, reinterpret_cast<void*>(bytes), 0);
    if (!buffer)
        freePixels(pixels, bytes);
    return buffer;
}

// Copies a picture as it is meant to be seen, in squares that the caches hold.
void copyTurned(const uint8_t* source, size_t sourceStride, const IntSize& size, uint8_t* target, size_t targetStride, const ISOBMFFParserSOS2::Orientation& orientation)
{
    constexpr int square = 16;
    auto offsetOf = [&](int right, int down) {
        return right * ptrdiff_t { 4 } + down * static_cast<ptrdiff_t>(targetStride);
    };
    ptrdiff_t alongRow = offsetOf(orientation.a, orientation.b);
    ptrdiff_t alongColumn = offsetOf(orientation.c, orientation.d);
    // Where a row or a column runs backwards, it starts at the other side.
    if (orientation.a + orientation.b < 0)
        target -= alongRow * (size.width() - 1);
    if (orientation.c + orientation.d < 0)
        target -= alongColumn * (size.height() - 1);
    for (int top = 0; top < size.height(); top += square) {
        for (int left = 0; left < size.width(); left += square) {
            int right = std::min(left + square, size.width());
            for (int y = top; y < std::min(top + square, size.height()); ++y) {
                auto* from = reinterpret_cast<const uint32_t*>(source + y * sourceStride);
                auto* to = target + left * alongRow + y * alongColumn;
                for (int x = left; x < right; ++x, to += alongRow)
                    *reinterpret_cast<uint32_t*>(to) = from[x];
            }
        }
    }
}

int64_t microseconds(const MediaTime& time)
{
    return time.toTimeScale(1000000).timeValue();
}

// Frames of the queue heard so far.
uint64_t heardFrames(const user_audio_status& status)
{
    return status.played > status.latency ? status.played - status.latency : 0;
}

} // namespace

MediaRendererSOS2::~MediaRendererSOS2()
{
    shutdown();
}

Ref<MediaRendererSOS2::Track> MediaRendererSOS2::addTrack(const ISOBMFFParserSOS2::Track& info, MediaThreadsSOS2&& thread, const AVCodecParameters* parameters)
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
        m_audioFailed = false;
        updateSound();
    }
    m_tracks.append(track);
    track->start(WTF::move(thread));
    return track;
}

void MediaRendererSOS2::removeTrack(Track& track)
{
    {
        Locker locker { m_lock };
        if (m_video == &track) {
            m_video = nullptr;
            dropFrames();
        } else if (m_audio == &track) {
            followMonotonicTime();
            m_audio = nullptr;
            m_sound.flush();
            updateSound();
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
    m_sound.flush();
    updateSound();
}

void MediaRendererSOS2::play()
{
    Locker locker { m_lock };
    m_playing = true;
    updateSound();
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
    updateSound();
}

void MediaRendererSOS2::seek(const MediaTime& time)
{
    Locker locker { m_lock };
    // Until the source buffers flush the tracks, a decoder thread could still
    // write a sample from before the seek and anchor the clock there.
    for (auto& track : m_tracks) {
        Locker trackLocker { track->m_lock };
        track->m_resting = false;
        track->invalidate();
    }
    // The sound queued from before the seek goes too: it was heard after the
    // seek, and the clock waited for it (half a second at most) before it
    // started. Source buffers flush their tracks after this as well; a media
    // file's demuxer only seeks.
    m_sound.flush();
    m_anchorTime = time;
    m_audioAnchored = false;
    m_anchorWall.reset();
    dropFrames();
    m_resumed.notifyAll();
}

void MediaRendererSOS2::rest(bool inView, bool playing)
{
    FloatSize size = naturalSize();
    bool small = playing && size.area() > restingArea;
    if (small)
        size.scale(std::sqrt(restingArea / size.area()));
    Locker locker { m_lock };
    for (auto& track : m_tracks) {
        Locker trackLocker { track->m_lock };
        track->m_resting = true;
        ++track->m_generation; // what is decoded waits no longer to be taken
        track->m_condition.notifyAll();
    }
    m_frames.clear();
    m_sound.flush();
    m_frameTaken.notifyAll();
    m_resumed.notifyAll();
    if (m_current && !inView) {
        m_current = smallerFrame(*m_current, expandedIntSize(size));
        m_currentIsSmall |= small;
    }
    returnMemory(m_current ? m_current->size().unclampedArea() * 4 : 0);
}

// In place of what it took before.
bool MediaRendererSOS2::takeMemory(Memory use)
{
    uint64_t bytes = memoryCost();
    {
        Locker locker { memoryLock };
        uint64_t taken = memoryTaken - m_memoryTaken + bytes;
        bool alone = use == Memory::Alone && decodingVideos == unsigned { m_decoding };
        uint64_t available = alone ? memoryForVideos(0, UINT64_MAX) : memoryForVideos(use == Memory::Spare ? leastLeftToGoOn : leastLeft);
        if (taken > memoryTaken && taken > available)
            return false;
        memoryTaken = taken;
        m_memoryTaken = bytes;
        decodingVideos += !m_decoding.exchange(true);
    }
    if (m_waitsForMemory.exchange(false)) {
        Locker locker { m_lock };
        if (m_video)
            m_video->wake();
    }
    return true;
}

bool MediaRendererSOS2::isMemoryShort(Memory use)
{
    Locker locker { memoryLock };
    return memoryTaken > memoryForVideos(use == Memory::Spare ? leastLeftUnnoticed : leastLeft);
}

bool MediaRendererSOS2::isShareReduced()
{
    Locker locker { memoryLock };
    return memoryForVideos(leastLeft) < memoryForPictures;
}

bool MediaRendererSOS2::needsMemory() const
{
    uint64_t bytes = memoryCost();
    Locker locker { memoryLock };
    return m_waitsForMemory || (m_decoding && m_memoryTaken != bytes);
}

void MediaRendererSOS2::returnMemory(uint64_t kept)
{
    Locker locker { memoryLock };
    memoryTaken -= std::exchange(m_memoryTaken, kept) - kept;
    if (!m_decoding.exchange(false))
        return;
    --decodingVideos;
    RunLoop::mainSingleton().dispatchAfter(1_s, freeSpareFrames);
}

MediaTime MediaRendererSOS2::clockTime(uint32_t* displayDelay) const
{
    if (followsAudio()) {
        if (!m_audioAnchored)
            return m_anchorTime;
        auto status = m_sound.status();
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

void MediaRendererSOS2::anchorAudio(const user_audio_status& status, MediaTime start)
{
    if (m_video) {
        Locker locker { m_video->m_lock };
        if (m_video->m_firstShownTime != INT64_MAX)
            start = std::min(start, MediaTime(m_video->m_firstShownTime, 1000000));
    }
    // What is written next is heard once what is queued was, and the clock
    // never goes back. Media that starts later than the clock waits at (18 ms
    // after a seek to 0 in a WebM file whose Opus frames start before 0)
    // follows silence, for as long as the queue has room: beyond that, the
    // clock moves on to it.
    if (start.isFinite() && start - m_anchorTime > MediaTime(status.capacity - status.queued, USER_AUDIO_RATE))
        m_anchorTime = start;
    m_anchorPosition = status.played + status.queued;
    m_heard = 0;
    m_audioAnchored = true;
    m_placeSound = true;
}

// Up to a quarter of a second ahead: advance() is back before it runs out.
void MediaRendererSOS2::playSilence()
{
    constexpr uint32_t silence = USER_AUDIO_RATE / 4;
    auto status = m_sound.status();
    if (!m_audioAnchored)
        anchorAudio(status, MediaTime::positiveInfiniteTime());
    if (status.queued >= silence)
        return;
    m_sound.write(nullptr, silence - status.queued);
    m_placeSound = true;
}

void MediaRendererSOS2::setVolume(float volume)
{
    Locker locker { m_lock };
    m_volume = volume;
    updateSound();
}

void MediaRendererSOS2::setMuted(bool muted)
{
    Locker locker { m_lock };
    m_muted = muted;
    updateSound();
}

void MediaRendererSOS2::updateSound()
{
    m_sound.setVolume(m_muted ? 0 : static_cast<unsigned>(std::lround(m_volume * USER_AUDIO_VOLUME_MAX)));
    m_sound.setPlaying(m_playing && followsAudio());
}

FloatSize MediaRendererSOS2::naturalSize() const
{
    Locker locker { m_lock };
    if (!m_naturalSize.isEmpty())
        return m_naturalSize;
    if (!m_video)
        return { };
    auto& info = m_video->info();
    return m_video->naturalSize({ static_cast<int>(info.width), static_cast<int>(info.height) }, info.pixelRatio);
}

IntSize MediaRendererSOS2::decodedSize() const
{
    Locker locker { m_lock };
    if (!m_decodedSize.isEmpty())
        return m_decodedSize;
    return m_video ? IntSize(m_video->info().width, m_video->info().height) : IntSize();
}

uint64_t MediaRendererSOS2::memoryCost() const
{
    // Pictures are in 4:2:0, with about half a byte a pixel of the decoder's
    // own notes on each.
    IntSize decoded = decodedSize();
    if (decoded.isEmpty())
        return 0;
    return decoded.unclampedArea() * 2 * m_decoderPictures + frameSize(decoded).unclampedArea() * 4 * heldFrames;
}

// The size the page paints video at, so that conversion on this decoder
// thread does all the scaling and the page's paint copies frames as they are.
// Sizes over maximumConvertedPixels keep the frame's own: Skia then scales
// what the page shows of it.
IntSize MediaRendererSOS2::frameSize(const IntSize& own) const
{
    Locker locker { m_lock };
    IntSize box = m_outputSize;
    if (box.isEmpty() || box.unclampedArea() > maximumConvertedPixels)
        return own;
    return box;
}

bool MediaRendererSOS2::advance()
{
    std::optional<Frame> shown;
    {
        Locker locker { m_lock };
        if (m_playing && followsAudio() && m_audio->ranOut())
            playSilence();
        if (m_showFirstFrame && m_frames.isEmpty() && m_video && m_video->ranOut())
            m_pictureMissing = true;
        // Without audio, the clock starts with the first frame to show, and
        // at once for audio alone that nothing decodes: it plays silently, as
        // in other browsers.
        if (m_playing && !m_anchorWall && !followsAudio() && ((m_audio && !m_video) || !m_frames.isEmpty() || m_current))
            m_anchorWall = MonotonicTime::now();
        // A frame shows the display's delay after it is taken: take it that
        // much before its sound is heard.
        uint32_t displayDelay = 0;
        MediaTime now = clockTime(&displayDelay);
        if (displayDelay)
            now = now + MediaTime(displayDelay, 1000000);
        // The first frame shows at once, but a picture that starts after the
        // sound at its time.
        if (m_showFirstFrame && !m_frames.isEmpty() && !(clockRuns() && m_frames[0].time > now)) {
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
        m_currentIsSmall = false;
        m_currentTime = shown->time;
        m_decodedSize = shown->decodedSize;
        m_naturalSize = shown->naturalSize;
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
    MediaTime start(time, 1000000);
    // Under the lock, so that a flush cannot slip between the generation
    // check and the write.
    Locker locker { m_lock };
    while (followsAudio() && m_audio == &track && track.current(generation)) {
        auto status = m_sound.status();
        if (!m_audioAnchored)
            anchorAudio(status, start);
        // From the end of what is queued to where the sound belongs.
        MediaTime end = m_anchorTime + MediaTime(status.played + status.queued - m_anchorPosition, USER_AUDIO_RATE);
        int64_t gap = (start - end).toTimeScale(USER_AUDIO_RATE).timeValue();
        bool follows = !m_placeSound && (!m_video || std::abs(gap) <= audioTolerance);
        if (follows || std::abs(gap) > maximumAudioGap)
            gap = 0;
        if (gap)
            m_placeSound = true;
        int64_t room = status.capacity - status.queued;
        if (gap > 0)
            m_sound.write(nullptr, std::min(gap, room));
        int64_t left = gap - room;
        if (left <= 0) {
            size_t late = std::min<size_t>(std::max<int64_t>(-gap, 0), pcm.size() / USER_AUDIO_CHANNELS);
            pcm = pcm.subspan(late * USER_AUDIO_CHANNELS);
            uint32_t written = pcm.empty() ? 0 : m_sound.write(pcm.data(), pcm.size() / USER_AUDIO_CHANNELS);
            if (written)
                m_placeSound = false;
            pcm = pcm.subspan(static_cast<size_t>(written) * USER_AUDIO_CHANNELS);
            if (pcm.empty())
                return true;
            start = start + MediaTime(late + written, USER_AUDIO_RATE);
            left = pcm.size() / USER_AUDIO_CHANNELS;
        }
        // A full queue drains in real time, a paused one not at all; a flush,
        // seek or teardown ends the wait.
        if (m_playing)
            m_resumed.waitFor(m_lock, Seconds(static_cast<double>(std::min<int64_t>(left, status.capacity / 2)) / USER_AUDIO_RATE));
        else
            m_resumed.wait(m_lock);
    }
    return false;
}

void MediaRendererSOS2::dropFrames()
{
    m_frames.clear();
    m_showFirstFrame = true;
    m_pictureMissing = false;
    m_frameTaken.notifyAll();
}

void MediaRendererSOS2::flushVideo()
{
    Locker locker { m_lock };
    dropFrames();
}

void MediaRendererSOS2::flushAudio()
{
    Locker locker { m_lock };
    if (!followsAudio())
        return;
    // The clock waits where it is for the audio enqueued next.
    m_anchorTime = clockTime();
    m_sound.flush();
    m_audioAnchored = false;
    m_resumed.notifyAll();
}

// Without a decoder, no sound would ever start the clock.
void MediaRendererSOS2::audioFailed(Track& track)
{
    Locker locker { m_lock };
    if (m_audio != &track || m_audioFailed)
        return;
    followMonotonicTime();
    m_audioFailed = true;
    m_sound.flush();
    updateSound();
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

MediaRendererSOS2::Track::~Track()
{
    avcodec_parameters_free(&m_parameters);
}

void MediaRendererSOS2::Track::start(MediaThreadsSOS2&& thread)
{
    m_thread = Thread::create(isVideo() ? "SOS2 video decoder"_s : "SOS2 audio decoder"_s, [protectedThis = Ref { *this }, thread = WTF::move(thread)] {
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
    m_inGap = false;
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
    m_inGap = false;
    m_endOfStream = false;
    m_firstShownTime = INT64_MAX;
    m_condition.notifyAll();
    notifyReady();
}

void MediaRendererSOS2::Track::endOfStream()
{
    Locker locker { m_lock };
    m_endOfStream = true;
    m_idle = false; // the decoder has frames left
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

bool MediaRendererSOS2::Track::isFull()
{
    Locker locker { m_lock };
    return m_queue.size() >= fullQueue();
}

bool MediaRendererSOS2::Track::inGap(bool passed)
{
    Locker locker { m_lock };
    m_inGap = passed && m_queue.isEmpty();
    return m_inGap;
}

bool MediaRendererSOS2::Track::ranOut()
{
    Locker locker { m_lock };
    return m_idle && (m_inGap || m_endOfStream);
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

FloatSize MediaRendererSOS2::Track::naturalSize(const IntSize& decoded, double pixelRatio) const
{
    double width = std::round(decoded.width() * pixelRatio);
    if (!(width >= 1 && width <= 16384))
        width = decoded.width();
    FloatSize size(width, decoded.height());
    return m_info.orientation.isSideways() ? size.transposedSize() : size;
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
    } else if (!setExtradata(*m_context, configuration))
        return false;
    m_context->pkt_timebase = AVRational { 1, 1000000 };
    if (isVideo()) {
        // Frames decode in parallel on the CPUs the page has, four at most,
        // while the process has threads to spare.
        int threads = std::clamp(static_cast<int>(sysconf(_SC_NPROCESSORS_ONLN)), 1, 4);
        if (threads > 1 && !m_frameThreads)
            m_frameThreads = MediaThreadsSOS2::take(threads, MediaThreadsSOS2::Use::Extra);
        m_renderer->m_hasExtraThreads = !!m_frameThreads;
        m_context->thread_count = m_frameThreads ? threads : 1;
        m_context->thread_type = FF_THREAD_FRAME;
        m_context->opaque = this;
        m_context->get_buffer2 = getPicture;
    }
    m_outputPictures = 0;
    return avcodec_open2(m_context, codec, nullptr) >= 0;
}

// avcodec_default_get_buffer2() with pictures from allocatePicture(), all
// planes of one together.
int MediaRendererSOS2::Track::getPicture(AVCodecContext* context, AVFrame* frame, int)
{
    auto format = static_cast<AVPixelFormat>(frame->format);
    int width = frame->width;
    int height = frame->height;
    int alignments[AV_NUM_DATA_POINTERS];
    avcodec_align_dimensions2(context, &width, &height, alignments);
    // Wider until the rows of every plane are aligned.
    bool aligned = false;
    while (!aligned) {
        if (int result = av_image_fill_linesizes(frame->linesize, format, width); result < 0)
            return result;
        aligned = true;
        for (unsigned i = 0; i < 4; ++i)
            aligned &= !(frame->linesize[i] % alignments[i]);
        width += width & -width;
    }
    int size = av_image_fill_pointers(frame->data, format, height, nullptr, frame->linesize);
    if (size < 0)
        return size;
    auto& track = *static_cast<Track*>(context->opaque);
    if (size != track.m_pictureSize) {
        av_buffer_pool_uninit(&track.m_pictures);
        track.m_pictureSize = size;
        track.m_pictureCount = 0;
        // Decoders may read past the end.
        track.m_pictures = av_buffer_pool_init2(size + AV_INPUT_BUFFER_PADDING_SIZE, &track, [](void* track, size_t bytes) {
            ++static_cast<Track*>(track)->m_pictureCount;
            return allocatePicture(bytes);
        }, nullptr);
    }
    frame->buf[0] = track.m_pictures ? av_buffer_pool_get(track.m_pictures) : nullptr;
    if (!frame->buf[0])
        return AVERROR(ENOMEM);
    av_image_fill_pointers(frame->data, format, height, frame->buf[0]->data, frame->linesize);
    frame->extended_data = frame->data;
    return 0;
}

bool MediaRendererSOS2::Track::waitForMemory()
{
    if (m_renderer->m_decoding || m_renderer->takeMemory(Memory::Spare))
        return true;
    Locker locker { m_lock };
    m_renderer->m_waitsForMemory = true;
    while (m_renderer->m_waitsForMemory && !m_stopping && !m_resting)
        m_condition.wait(m_lock);
    return !m_renderer->m_waitsForMemory.exchange(false);
}

void MediaRendererSOS2::Track::closeDecoder()
{
    avcodec_free_context(&m_context);
    if (std::exchange(m_frameThreads, std::nullopt))
        m_renderer->m_hasExtraThreads = false;
    av_packet_free(&m_packet);
    av_frame_free(&m_frame);
    av_buffer_pool_uninit(&m_pictures);
    m_pictureSize = 0;
    sws_freeContext(std::exchange(m_converter, nullptr));
    m_scalerSetup = { };
    av_freep(&m_planes[0]);
    m_planesSetup = { };
    freeResampler();
}

void MediaRendererSOS2::Track::run()
{
    bool opened = false;
    bool closed = m_active; // at first and after a rest: the next sample opens the decoder
    while (true) {
        RefPtr<MediaSampleSOS2> sample;
        unsigned generation;
        {
            Locker locker { m_lock };
            while (!m_stopping && !(m_resting && opened) && (m_resting || (m_queue.isEmpty() && !(m_endOfStream && !m_drained)))) {
                m_idle = true;
                m_condition.wait(m_lock);
            }
            m_idle = false;
            if (m_stopping)
                break;
            if (m_resting) {
                locker.unlockEarly();
                closeDecoder();
                opened = false;
                closed = m_active;
                continue;
            }
            generation = m_generation;
            if (!m_queue.isEmpty()) {
                sample = m_queue.takeFirst();
                notifyReady();
                if (m_waitingForRoom)
                    m_condition.notifyAll();
            }
        }
        if (m_active && sample && isVideo() && !waitForMemory())
            continue;
        // A quality switch brings its own decoder configuration.
        if (m_active && sample && (closed || !equalSpans(sample->configuration().span(), m_configuration.span()))) {
            closed = false;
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
        if (!sample)
            m_drained = true;
    }
    closeDecoder();
    if (m_active && isVideo())
        m_renderer->returnMemory(0);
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
        m_pixelRatio = sample->pixelRatio();
        // On the way to the time sought, pictures that no other needs are left
        // out: H.264 decodes two to three times as fast.
        m_context->skip_frame = isVideo() && sample->isNonDisplaying() ? AVDISCARD_NONREF : AVDISCARD_DEFAULT;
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
        int64_t time = m_frame->best_effort_timestamp != AV_NOPTS_VALUE ? m_frame->best_effort_timestamp : m_frame->pts;
        bool shown;
        {
            Locker locker { m_lock };
            shown = !m_stopping && generation == m_generation && time >= m_firstShownTime;
        }
        if (shown && isVideo())
            outputVideo(generation, time);
        else if (shown)
            outputAudio(generation, time);
        av_frame_unref(m_frame);
    }
}

void MediaRendererSOS2::Track::outputVideo(unsigned generation, int64_t time)
{
    // By then a decoder has all the pictures that it keeps.
    if (++m_outputPictures > 32)
        m_renderer->m_decoderPictures = m_pictureCount.load();
    if (m_frame->width <= 0 || m_frame->height <= 0 || m_frame->width > 16384 || m_frame->height > 16384)
        return;
    IntSize decodedSize { m_frame->width, m_frame->height };
    auto& orientation = m_info.orientation;
    IntSize shownSize = m_renderer->frameSize(orientation.isSideways() ? decodedSize.transposedSize() : decodedSize);
    if (shownSize.width() <= 0 || shownSize.height() <= 0 || shownSize.width() > 16384 || shownSize.height() > 16384)
        return;
    IntSize size = orientation.isSideways() ? shownSize.transposedSize() : shownSize; // before it is turned
    auto format = static_cast<AVPixelFormat>(m_frame->format);
    const uint8_t* const* source = m_frame->data;
    const int* sourceStrides = m_frame->linesize;
    int width = m_frame->width, height = m_frame->height, outputHeight = size.height();
    if ((format == AV_PIX_FMT_YUV420P || format == AV_PIX_FMT_YUVJ420P) && (width != size.width() || height != size.height())) {
        outputHeight = (size.height() + 1) & ~1; // a spare row below an odd height
        std::array<int, 3> planesSetup { size.width(), size.height(), format };
        if (planesSetup != m_planesSetup) {
            av_freep(&m_planes[0]);
            m_planesSetup = { };
            if (av_image_alloc(m_planes, m_planeStrides, size.width(), outputHeight, format, 64) < 0)
                return;
            m_planesSetup = planesSetup;
        }
        m_yuvScaler.scale(m_frame->data, m_frame->linesize, { width, height }, m_planes, m_planeStrides, size);
        source = m_planes;
        sourceStrides = m_planeStrides;
        width = size.width();
        height = outputHeight;
    }
    // FFmpeg's direct 4:2:0 conversions take pairs of rows, the NEON one also
    // whole 16-pixel groups, else its general scaler runs, C code on ARM. So
    // with an odd height the spare row of a frame scaled above converts too,
    // and any unscaled frame converts that much wider where its planes have
    // the room (one 853 pixels wide, across the phones' pages, as 864). The
    // image keeps its own size in the larger buffer.
    int convertWidth = width;
    if ((format == AV_PIX_FMT_YUV420P || format == AV_PIX_FMT_YUVJ420P) && width == size.width() && height == outputHeight) {
        int wider = (width + 15) & ~15;
        if (sourceStrides[0] >= wider && sourceStrides[1] >= wider / 2 && sourceStrides[2] >= wider / 2)
            convertWidth = wider;
    }
    int outputWidth = convertWidth == width ? size.width() : convertWidth;
    if (outputWidth <= 0 || outputWidth > 16384)
        return;
    m_converter = sws_getCachedContext(m_converter, convertWidth, height, format,
        outputWidth, outputHeight, AV_PIX_FMT_BGRA, SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!m_converter)
        return;
    // HD video is BT.709, which the scaler does not assume.
    bool fullRange = m_frame->color_range == AVCOL_RANGE_JPEG;
    int colorspace = m_frame->colorspace == AVCOL_SPC_BT709 || (m_frame->colorspace == AVCOL_SPC_UNSPECIFIED && m_frame->height > 576) ? SWS_CS_ITU709 : SWS_CS_DEFAULT;
    std::array<int, 7> setup { convertWidth, height, m_frame->format, outputWidth, outputHeight, colorspace, fullRange };
    if (setup != m_scalerSetup) {
        sws_setColorspaceDetails(m_converter, sws_getCoefficients(colorspace), fullRange, sws_getCoefficients(SWS_CS_DEFAULT), 1, 0, 1 << 16, 1 << 16);
        m_scalerSetup = setup;
    }
    // Pad rows to 128 bytes so FFmpeg's SIMD converters never write past a
    // narrow buffer. With no side over 16384, a frame has 1 GiB at most.
    auto strideOf = [](int width) {
        return roundUpToMultipleOf<128>(static_cast<size_t>(width) * 4);
    };
    size_t stride = strideOf(outputWidth);
    size_t bytes = stride * outputHeight;
    auto* pixels = takeFrame(bytes);
    if (!pixels)
        return;
    uint8_t* planes[4] = { pixels, nullptr, nullptr, nullptr };
    int strides[4] = { static_cast<int>(stride), 0, 0, 0 };
    sws_scale(m_converter, source, sourceStrides, 0, height, planes, strides);
    if (!orientation.isUpright()) {
        size_t turnedStride = strideOf(shownSize.width());
        size_t turnedBytes = turnedStride * shownSize.height();
        auto* turned = takeFrame(turnedBytes);
        if (turned)
            copyTurned(pixels, stride, size, turned, turnedStride, orientation);
        giveFrame({ pixels, bytes });
        if (!turned)
            return;
        pixels = turned;
        bytes = turnedBytes;
        stride = turnedStride;
    }
    auto info = SkImageInfo::Make(shownSize.width(), shownSize.height(), kBGRA_8888_SkColorType, kOpaque_SkAlphaType, SkColorSpace::MakeSRGB());
    auto image = imageOfFrame(pixels, bytes, info, stride);
    if (!image)
        return;
    // The container's goes before the picture's own.
    double pixelRatio = m_pixelRatio;
    if (auto ratio = m_frame->sample_aspect_ratio; !pixelRatio && ratio.num > 0 && ratio.den > 0)
        pixelRatio = av_q2d(ratio);
    m_renderer->pushFrame(*this, generation, { MediaTime(time, 1000000), WTF::move(image), decodedSize, naturalSize(decodedSize, pixelRatio) });
}

void MediaRendererSOS2::Track::outputAudio(unsigned generation, int64_t time)
{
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
    m_renderer->writeAudio(*this, generation, time, m_pcm.span().first(static_cast<size_t>(count) * USER_AUDIO_CHANNELS));
}

// The layout's copy may hold a channel map of its own.
void MediaRendererSOS2::Track::freeResampler()
{
    swr_free(&m_resampler);
    av_channel_layout_uninit(&m_resamplerLayout);
}

} // namespace WebCore
