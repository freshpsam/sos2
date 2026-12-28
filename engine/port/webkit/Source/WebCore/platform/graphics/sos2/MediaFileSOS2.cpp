#include "config.h"
#include "MediaFileSOS2.h"

#include "FFmpegSOS2.h"
#include "MediaSampleSOS2.h"
#include "ParsedContentRange.h"
#include "ResourceError.h"
#include "ResourceRequest.h"
#include "ResourceResponse.h"
#include "SharedBuffer.h"
#include <wtf/CheckedArithmetic.h>
#include <wtf/MainThread.h>
#include <wtf/text/MakeString.h>

namespace WebCore {

namespace {

constexpr uint64_t blockSize = 64 * KB;
// 8 MiB a file. Where the server takes ranges, the download pauses 4 MiB
// ahead of the demuxer and goes on once the demuxer is within 2 MiB. Where it
// takes none, 32 MiB, all that a response may bring (HTTP::maximumBody).
constexpr size_t cacheBlocks = 128;
constexpr size_t cacheBlocksWithoutRanges = 512;
constexpr uint64_t readAhead = 4 * MB;
constexpr uint64_t resumeAhead = 2 * MB;
// So much of a resting file stays: a short clip wakes without the network.
constexpr size_t restingBlocks = 16;
// A download this little short of what the demuxer waits for is waited for
// rather than restarted there.
constexpr uint64_t nearby = 256 * KB;
constexpr int ioBufferSize = 32 * KB;
// How much further the enqueued media reaches before the player hears.
constexpr int64_t reportStep = 500000; // microseconds

MediaTime microseconds(int64_t time)
{
    return MediaTime(time, 1000000);
}

ISOBMFFParserSOS2::Orientation orientationOf(const AVCodecParameters& parameters)
{
    auto* data = av_packet_side_data_get(parameters.coded_side_data, parameters.nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX);
    std::array<int32_t, 9> matrix;
    if (!data || data->size < sizeof(matrix))
        return { };
    memcpy(matrix.data(), data->data, sizeof(matrix));
    return ISOBMFFParserSOS2::Orientation::fromMatrix(matrix[0], matrix[1], matrix[3], matrix[4]);
}

} // namespace

MediaFileSOS2::MediaFileSOS2(MediaRendererSOS2& renderer, Function<void()>&& changed)
    : m_renderer(renderer)
    , m_changed(WTF::move(changed))
{
}

MediaFileSOS2::~MediaFileSOS2() = default;

void MediaFileSOS2::load(Ref<PlatformMediaResourceLoader>&& loader, const URL& url, MediaThreadsSOS2&& threads)
{
    m_loader = WTF::move(loader);
    m_url = url;
    startDownload(0);
    auto thread = threads.takeOne();
    m_trackThreads = WTF::move(threads);
    Thread::create("SOS2 media demuxer"_s, [protectedThis = Ref { *this }, thread = WTF::move(thread)] {
        protectedThis->run();
    })->detach();
}

void MediaFileSOS2::seek(const MediaTime& time, unsigned id)
{
    m_resting = false;
    Vector<Ref<MediaRendererSOS2::Track>> tracks;
    {
        Locker locker { m_lock };
        m_seekTime = time;
        m_seekId = id;
        m_interrupted = true;
        tracks = m_tracks;
        m_condition.notifyAll();
    }
    // The demuxer may wait for room in a queue.
    for (auto& track : tracks)
        track->wake();
}

void MediaFileSOS2::rest()
{
    postChanged();
    if (!m_rangesSupported)
        return;
    m_resting = true;
    stopDownload();
    Locker locker { m_lock };
    if (m_blocks.size() > restingBlocks)
        m_blocks.clear();
}

void MediaFileSOS2::stop()
{
    if (std::exchange(m_stopped, true))
        return;
    // What is not thread-safe goes here, before the demuxer thread can hold
    // the last reference.
    m_changed = nullptr;
    stopDownload();
    m_loader = nullptr;
    m_url = { };
    Vector<Ref<MediaRendererSOS2::Track>> tracks;
    {
        Locker locker { m_lock };
        m_stopping = true;
        m_interrupted = true;
        m_blocks.clear();
        tracks = std::exchange(m_tracks, { });
        m_condition.notifyAll();
    }
    for (auto& track : tracks)
        m_renderer->removeTrack(track);
}

MediaFileSOS2::State MediaFileSOS2::state()
{
    Locker locker { m_lock };
    if (m_state.metadata)
        updateState();
    if (!m_state.full)
        m_reportedFull = false;
    State state = m_state;
    for (auto& block : m_blocks)
        state.cached += block.bytes.size();
    state.complete = m_size && state.cached == *m_size;
    state.loading = !!m_resource;
    return state;
}

void MediaFileSOS2::updateState()
{
    auto& state = m_state;
    auto& first = m_streams.first(); // video, if there is any
    auto& last = m_streams.last();
    bool firstInGap = first.track->inGap(first.others >= last.track->fullQueue());
    bool lastInGap = last.track->inGap(last.others >= first.track->fullQueue());
    state.full = first.track->isFull() || last.track->isFull();
    // As far as every track goes, but for one in a gap, or at the end of the
    // file, where each has all there is.
    int64_t end = state.atEnd ? std::max(first.end, last.end) : firstInGap ? last.end : lastInGap ? first.end : std::min(first.end, last.end);
    state.end = end > INT64_MIN ? microseconds(end) : MediaTime::invalidTime();
    // A seek is done once there is media to show, or none near.
    if (m_seeking && (first.shown || firstInGap || state.atEnd))
        state.seeked = std::exchange(m_seeking, 0);
}

void MediaFileSOS2::postChanged()
{
    if (m_changePosted.exchange(true))
        return;
    callOnMainThread([protectedThis = Ref { *this }] {
        protectedThis->m_changePosted = false;
        if (protectedThis->m_changed)
            protectedThis->m_changed();
    });
}

void MediaFileSOS2::postSchedule()
{
    if (std::exchange(m_schedulePosted, true))
        return;
    callOnMainThread([protectedThis = Ref { *this }] {
        if (!protectedThis->m_stopped)
            protectedThis->schedule();
    });
}

// The download.

void MediaFileSOS2::startDownload(uint64_t position)
{
    ResourceRequest request { URL { m_url } };
    request.setAllowCookies(true);
    // Asked from the start as well: a 206 says the server takes ranges.
    request.setHTTPHeaderField(HTTPHeaderName::Range, makeString("bytes="_s, position, '-'));
    m_requested = position;
    m_downloadPosition = position;
    m_skip = 0;
    m_resource = m_loader->requestResource(WTF::move(request), PlatformMediaResourceLoader::LoadOption::DisallowCaching);
    if (RefPtr resource = m_resource)
        resource->setClient(Ref { *this });
    else {
        Locker locker { m_lock };
        m_failed = true;
        m_condition.notifyAll();
    }
    postChanged();
}

void MediaFileSOS2::stopDownload()
{
    if (RefPtr resource = std::exchange(m_resource, nullptr))
        resource->shutdown();
}

void MediaFileSOS2::schedule()
{
    std::optional<uint64_t> start;
    {
        Locker locker { m_lock };
        m_schedulePosted = false;
        if (m_stopping || m_failed || m_resting)
            return;
        auto missing = firstMissing(m_readPosition);
        if (!missing)
            return;
        // A server without ranges sends the file from its start again.
        if (m_resource) {
            if (*missing < m_downloadPosition || (m_rangesSupported && *missing - m_downloadPosition > nearby))
                start = missing;
        } else if (*missing < m_readPosition + resumeAhead)
            start = missing;
    }
    if (!start)
        return;
    stopDownload();
    startDownload(*start);
}

void MediaFileSOS2::responseReceived(PlatformMediaResource& resource, const ResourceResponse& response, CompletionHandler<void(ShouldContinuePolicyCheck)>&& completionHandler)
{
    if (&resource != m_resource.get()) {
        completionHandler(ShouldContinuePolicyCheck::No);
        return;
    }
    int status = response.httpStatusCode();
    std::optional<uint64_t> size;
    uint64_t first = 0;
    auto range = response.contentRange();
    if (status == 206 && range.isValid()) {
        first = range.firstBytePosition();
        if (range.instanceLength() != ParsedContentRange::unknownLength)
            size = range.instanceLength();
        m_rangesSupported = true;
    } else {
        // A whole file sent for a range: later ranges would be as well.
        m_rangesSupported = !m_requested && equalLettersIgnoringASCIICase(response.httpHeaderField(HTTPHeaderName::AcceptRanges), "bytes"_s);
        // Decompressed, a body is longer than the length it was sent with.
        if (response.expectedContentLength() > 0 && response.httpHeaderField(HTTPHeaderName::ContentEncoding).isEmpty())
            size = response.expectedContentLength();
    }
    if ((status && (status < 200 || status > 299)) || first > m_requested) {
        completionHandler(ShouldContinuePolicyCheck::No);
        loadFailed(resource, ResourceError { });
        return;
    }
    completionHandler(ShouldContinuePolicyCheck::Yes);
    m_skip = m_requested - first;
    Locker locker { m_lock };
    if (!m_size)
        m_size = size;
    m_responded = true;
    m_state.passedAccessControlCheck = resource.didPassAccessControlCheck();
    m_condition.notifyAll();
}

void MediaFileSOS2::dataReceived(PlatformMediaResource& resource, const SharedBuffer& buffer)
{
    if (&resource != m_resource.get())
        return;
    auto data = buffer.span();
    size_t skipped = std::min<uint64_t>(m_skip, data.size());
    m_skip -= skipped;
    data = data.subspan(skipped);
    bool pause;
    {
        Locker locker { m_lock };
        m_state.received += data.size();
        while (!data.empty()) {
            uint64_t index = m_downloadPosition / blockSize;
            size_t offset = m_downloadPosition % blockSize;
            size_t count = std::min<size_t>(data.size(), blockSize - offset);
            auto* block = findBlock(index);
            if (!block && !offset)
                block = addBlock(index);
            // A block fills from its start: bytes it has are kept, and those
            // after a gap are not.
            if (block && block->bytes.size() >= offset && block->bytes.size() < offset + count)
                block->bytes.append(data.subspan(block->bytes.size() - offset, offset + count - block->bytes.size()));
            m_downloadPosition += count;
            data = data.subspan(count);
        }
        m_condition.notifyAll();
        pause = m_rangesSupported && m_downloadPosition >= m_readPosition + readAhead;
    }
    if (pause) {
        stopDownload();
        postChanged();
    }
}

void MediaFileSOS2::loadFailed(PlatformMediaResource& resource, const ResourceError&)
{
    if (&resource != m_resource.get())
        return;
    stopDownload();
    {
        Locker locker { m_lock };
        m_failed = true;
        m_condition.notifyAll();
    }
    postChanged();
}

void MediaFileSOS2::loadFinished(PlatformMediaResource& resource, const NetworkLoadMetrics&)
{
    if (&resource != m_resource.get())
        return;
    m_resource = nullptr;
    {
        // It ran to the end of the file.
        Locker locker { m_lock };
        if (!m_size)
            m_size = m_downloadPosition - m_skip;
        m_condition.notifyAll();
    }
    schedule();
    postChanged();
}

// The cache.

auto MediaFileSOS2::findBlock(uint64_t index) -> Block*
{
    for (auto& block : m_blocks) {
        if (block.index == index)
            return &block;
    }
    return nullptr;
}

// A full cache gives up the block farthest from the demuxer, counting those
// behind it double; or keeps the new one out if that is farther still. A page
// that runs short of memory holds no whole files.
auto MediaFileSOS2::addBlock(uint64_t index) -> Block*
{
    bool whole = !m_rangesSupported && !MediaRendererSOS2::isShareReduced();
    if (m_blocks.size() >= (whole ? cacheBlocksWithoutRanges : cacheBlocks)) {
        uint64_t reader = m_readPosition / blockSize;
        auto distance = [&](uint64_t at) {
            return at < reader ? (reader - at) * 2 : at - reader;
        };
        size_t farthest = 0;
        for (size_t i = 1; i < m_blocks.size(); ++i) {
            if (distance(m_blocks[i].index) > distance(m_blocks[farthest].index))
                farthest = i;
        }
        if (distance(m_blocks[farthest].index) <= distance(index))
            return nullptr;
        m_blocks.removeAt(farthest);
    }
    m_blocks.append(Block { index, { } });
    m_blocks.last().bytes.reserveInitialCapacity(blockSize);
    return &m_blocks.last();
}

std::optional<uint64_t> MediaFileSOS2::firstMissing(uint64_t position)
{
    for (uint64_t index = position / blockSize; ; ++index) {
        uint64_t start = index * blockSize;
        if (m_size && std::max(start, position) >= *m_size)
            return std::nullopt;
        auto* block = findBlock(index);
        uint64_t end = start + (block ? block->bytes.size() : 0);
        if (end < start + blockSize && (!m_size || end < *m_size))
            return end;
    }
}

int MediaFileSOS2::read(uint8_t* data, int size)
{
    if (size <= 0)
        return 0;
    Locker locker { m_lock };
    while (true) {
        if (m_stopping)
            return AVERROR_EXIT;
        if (m_size && m_readPosition >= *m_size)
            return AVERROR_EOF;
        if (auto* block = findBlock(m_readPosition / blockSize)) {
            size_t offset = m_readPosition % blockSize;
            if (block->bytes.size() > offset) {
                size_t count = std::min<size_t>(block->bytes.size() - offset, size);
                memcpy(data, block->bytes.subspan(offset, count).data(), count);
                // Reading on may let the download go on.
                if ((m_readPosition + count) / blockSize != m_readPosition / blockSize)
                    postSchedule();
                m_readPosition += count;
                return count;
            }
        }
        if (m_failed)
            return AVERROR(EIO);
        postSchedule();
        m_condition.wait(m_lock);
    }
}

// FFmpeg asks for the size and seeks from the start, nothing else.
int64_t MediaFileSOS2::seek(int64_t offset, int whence)
{
    Locker locker { m_lock };
    if (whence == AVSEEK_SIZE)
        return m_size ? static_cast<int64_t>(*m_size) : -1;
    if (whence != SEEK_SET || offset < 0)
        return -1;
    m_readPosition = static_cast<uint64_t>(offset);
    return offset;
}

// The demuxer.

void MediaFileSOS2::run()
{
    {
        // FFmpeg asks the size first, which the response says.
        Locker locker { m_lock };
        while (!m_responded && !m_failed && !m_stopping)
            m_condition.wait(m_lock);
    }
    auto* buffer = static_cast<uint8_t*>(av_malloc(ioBufferSize));
    auto* io = buffer ? avio_alloc_context(buffer, ioBufferSize, 0, this, [](void* file, uint8_t* data, int size) {
        return static_cast<MediaFileSOS2*>(file)->read(data, size);
    }, nullptr, [](void* file, int64_t offset, int whence) {
        return static_cast<MediaFileSOS2*>(file)->seek(offset, whence);
    }) : nullptr;
    if (!io)
        av_free(buffer);
    AVFormatContext* format = io ? avformat_alloc_context() : nullptr;
    bool opened = false;
    if (format) {
        format->pb = io;
        format->flags |= AVFMT_FLAG_CUSTOM_IO;
        opened = avformat_open_input(&format, nullptr, nullptr, nullptr) >= 0 && avformat_find_stream_info(format, nullptr) >= 0 && openTracks(*format);
    }
    m_trackThreads = { }; // those no track took
    if (opened)
        demux(*format);
    else {
        Locker locker { m_lock };
        m_state.error = m_failed ? Error::Network : Error::Format;
    }
    postChanged();
    avformat_close_input(&format);
    if (io)
        av_freep(&io->buffer);
    avio_context_free(&io);
}

// The first video and audio streams FFmpeg decodes here play; a file with
// neither is not supported.
bool MediaFileSOS2::openTracks(AVFormatContext& format)
{
    int chosen[2] = { -1, -1 };
    for (unsigned i = 0; i < format.nb_streams; ++i) {
        auto& stream = *format.streams[i];
        auto type = stream.codecpar->codec_type;
        int kind = type == AVMEDIA_TYPE_VIDEO ? 0 : type == AVMEDIA_TYPE_AUDIO ? 1 : -1;
        // Cover art is a picture, not video.
        if (kind >= 0 && chosen[kind] < 0 && !(stream.disposition & AV_DISPOSITION_ATTACHED_PIC) && avcodec_find_decoder(stream.codecpar->codec_id))
            chosen[kind] = i;
        else
            stream.discard = AVDISCARD_ALL;
    }
    Vector<Ref<MediaRendererSOS2::Track>> tracks;
    for (int kind = 0; kind < 2; ++kind) {
        if (chosen[kind] < 0)
            continue;
        auto& stream = *format.streams[chosen[kind]];
        auto& parameters = *stream.codecpar;
        ISOBMFFParserSOS2::Track info;
        info.id = chosen[kind] + 1;
        info.kind = kind ? ISOBMFFParserSOS2::Kind::Audio : ISOBMFFParserSOS2::Kind::Video;
        info.timescale = 1000000;
        if (!kind) {
            if (parameters.width <= 0 || parameters.height <= 0 || parameters.width > 16384 || parameters.height > 16384)
                continue;
            info.width = static_cast<uint32_t>(parameters.width);
            info.height = static_cast<uint32_t>(parameters.height);
            auto ratio = av_guess_sample_aspect_ratio(&format, &stream, nullptr);
            info.pixelRatio = ratio.num > 0 && ratio.den > 0 ? av_q2d(ratio) : 0;
            info.orientation = orientationOf(parameters);
        } else {
            info.sampleRate = parameters.sample_rate > 0 ? static_cast<uint32_t>(parameters.sample_rate) : 0;
            info.channels = parameters.ch_layout.nb_channels > 0 ? static_cast<uint16_t>(std::min(parameters.ch_layout.nb_channels, 64)) : 0;
        }
        Ref track = m_renderer->addTrack(info, m_trackThreads.takeOne(), &parameters);
        m_streams.append(Stream { chosen[kind], track.copyRef(), SharedBuffer::create() });
        tracks.append(WTF::move(track));
    }
    if (tracks.isEmpty())
        return false;
    {
        Locker locker { m_lock };
        if (m_stopping) {
            locker.unlockEarly();
            for (auto& track : tracks)
                m_renderer->removeTrack(track);
            return false;
        }
        m_tracks = WTF::move(tracks);
        m_state.metadata = true;
        m_state.start = MediaTime::zeroTime();
        // A file that starts late lasts until its end; one without a duration
        // lasts until the demuxer finds its end.
        m_state.duration = MediaTime::positiveInfiniteTime();
        if (format.duration != AV_NOPTS_VALUE && format.duration > 0) {
            int64_t startOffset = format.start_time != AV_NOPTS_VALUE ? std::max<int64_t>(format.start_time, 0) : 0;
            auto total = CheckedInt64(format.duration) + startOffset;
            m_state.duration = microseconds(total.hasOverflowed() ? INT64_MAX : total.value());
            m_durationEstimated = format.duration_estimation_method == AVFMT_DURATION_FROM_BITRATE;
        }
        postChanged();
    }
    return true;
}

void MediaFileSOS2::demux(AVFormatContext& format)
{
    AVPacket* packet = av_packet_alloc();
    bool atEnd = false;
    while (packet) {
        std::optional<MediaTime> time;
        unsigned seek = 0;
        {
            Locker locker { m_lock };
            // At the end, the demuxer waits for a seek.
            while (!m_stopping && !m_seekTime && atEnd)
                m_condition.wait(m_lock);
            if (m_stopping)
                break;
            if ((time = std::exchange(m_seekTime, std::nullopt))) {
                seek = m_seekId;
                m_interrupted = false;
            }
        }
        if (time) {
            // Here rather than on the main thread: no sample from before the
            // seek comes after it.
            m_renderer->seek(*time);
            {
                Locker locker { m_lock };
                m_seeking = seek;
                m_state.atEnd = false;
                m_state.start = *time;
                for (auto& stream : m_streams) {
                    stream.end = INT64_MIN;
                    stream.shown = false;
                    stream.others = 0;
                }
            }
            int64_t target = time->toMicroseconds();
            if (avformat_seek_file(&format, -1, INT64_MIN, target, target, 0) < 0)
                avformat_seek_file(&format, -1, INT64_MIN, target, INT64_MAX, 0);
            m_seekTarget = target;
            m_reportedEnd = MediaTime::invalidTime();
            atEnd = false;
            continue;
        }
        int result = av_read_frame(&format, packet);
        if (result >= 0) {
            enqueue(format, *packet);
            av_packet_unref(packet);
            continue;
        }
        if (result == AVERROR(EAGAIN))
            continue;
        Locker locker { m_lock };
        if (m_stopping)
            break;
        if (m_failed) {
            m_state.error = Error::Network;
            break;
        }
        // The end, or damage, after which nothing more plays.
        locker.unlockEarly();
        endOfStream();
        atEnd = true;
    }
    av_packet_free(&packet);
}

void MediaFileSOS2::enqueue(AVFormatContext& format, AVPacket& packet)
{
    Stream* stream = nullptr;
    for (auto& candidate : m_streams) {
        if (candidate.index == packet.stream_index)
            stream = &candidate;
    }
    if (!stream || packet.size < 0 || (packet.size > 0 && !packet.data))
        return;
    auto timeBase = format.streams[packet.stream_index]->time_base;
    auto microsecondsOf = [&](int64_t time) {
        return av_rescale_q(time, timeBase, AVRational { 1, 1000000 });
    };
    int64_t pts = packet.pts != AV_NOPTS_VALUE ? packet.pts : packet.dts;
    pts = pts != AV_NOPTS_VALUE ? microsecondsOf(pts) : stream->next;
    int64_t dts = packet.dts != AV_NOPTS_VALUE ? microsecondsOf(packet.dts) : pts;
    int64_t duration = packet.duration > 0 ? microsecondsOf(packet.duration) : 0;
    auto checkedNext = CheckedInt64(pts) + duration;
    int64_t packetEnd = checkedNext.hasOverflowed() ? INT64_MAX : checkedNext.value();
    stream->next = packetEnd;

    auto& track = stream->track.get();
    if (!track.isReadyForMoreSamples() && !m_reportedFull.exchange(true))
        postChanged();
    // A seek or stop drops the packet.
    if (!track.waitForRoom(m_interrupted))
        return;
    FloatSize size;
    if (track.isVideo())
        size = { static_cast<float>(track.info().width), static_cast<float>(track.info().height) };
    Ref sample = MediaSampleSOS2::create(SharedBuffer::create(std::span<const uint8_t> { packet.data, static_cast<size_t>(packet.size) }), stream->configuration.copyRef(),
        stream->index + 1, microseconds(pts), microseconds(dts), microseconds(duration), packet.flags & AV_PKT_FLAG_KEY, size, track.info().pixelRatio);
    // What an edit list leaves out, and after a seek what ends before the
    // target, only decodes.
    auto checkedShownEnd = CheckedInt64(pts) + std::max<int64_t>(duration, 1);
    int64_t shownEnd = checkedShownEnd.hasOverflowed() ? INT64_MAX : checkedShownEnd.value();
    bool shown = !(packet.flags & AV_PKT_FLAG_DISCARD) && (!m_seekTarget || shownEnd > *m_seekTarget);
    if (!shown) {
        Ref copy = sample->createNonDisplayingCopy();
        sample = static_cast<MediaSampleSOS2&>(copy.get());
    }

    Locker locker { m_lock };
    track.enqueue(WTF::move(sample));
    stream->end = std::max(stream->end, packetEnd);
    stream->shown |= shown;
    for (auto& candidate : m_streams)
        candidate.others = &candidate == stream ? 0 : candidate.others + shown;
    bool seeking = m_seeking;
    updateState();
    auto& end = m_state.end;
    bool further = end.isValid() && (!m_reportedEnd.isValid() || end - m_reportedEnd >= microseconds(reportStep));
    if (further) {
        m_reportedEnd = end;
        if (m_durationEstimated && end > m_state.duration)
            m_state.duration = end;
    }
    if (further || (seeking && !m_seeking))
        postChanged();
}

void MediaFileSOS2::endOfStream()
{
    for (auto& stream : m_streams)
        stream.track->endOfStream();
    Locker locker { m_lock };
    m_state.atEnd = true;
    updateState();
    if (m_state.end.isValid()) {
        if (std::exchange(m_durationEstimated, false) || !m_state.duration.isFinite())
            m_state.duration = m_state.end;
    } else if (m_durationEstimated) // a seek past the end
        m_state.duration = std::min(m_state.duration, m_state.start);
    postChanged();
}

} // namespace WebCore
