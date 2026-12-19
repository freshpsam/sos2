#include "config.h"
#include "AudioFileReader.h"

#if ENABLE(WEB_AUDIO)

#include "AudioBus.h"
#include <array>
#include <stdio.h>
#include <wtf/CheckedArithmetic.h>
#include <wtf/StdLibExtras.h>
#include <wtf/Vector.h>

WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/mem.h>
#include <libswresample/swresample.h>
}
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END

namespace WebCore {

namespace {

// The most samples, over all channels, a file decodes to: 256 MiB of floats
// on 64-bit systems, 128 MiB on 32-bit ones, besides the AudioBuffer's copy.
// More, which an OfflineAudioContext's high rate can ask of a small file,
// fails rather than exhausting the page's memory.
#if CPU(ADDRESS64)
constexpr size_t maximumSamples = 1 << 26;
#else
constexpr size_t maximumSamples = 1 << 25;
#endif
// As many channels as an AudioBuffer can have.
constexpr int maximumChannels = 32;
constexpr int ioBufferSize = 16384;

// Demuxes and decodes a file in memory with FFmpeg, converting its audio to
// planar floats at the rate asked for.
class Decoder {
public:
    explicit Decoder(std::span<const uint8_t> data)
        : m_data(data)
    {
    }
    ~Decoder();

    RefPtr<AudioBus> decode(float sampleRate);

private:
    static int read(void*, uint8_t*, int);
    static int64_t seek(void*, int64_t, int);
    bool open();
    bool decodePacket(const AVPacket*);
    bool convert(const AVFrame*);

    std::span<const uint8_t> m_data;
    size_t m_position { 0 };
    AVIOContext* m_io { nullptr };
    AVFormatContext* m_format { nullptr };
    AVCodecContext* m_codec { nullptr };
    AVPacket* m_packet { nullptr };
    AVFrame* m_frame { nullptr };
    SwrContext* m_resampler { nullptr };
    AVChannelLayout m_inputLayout { };
    AVChannelLayout m_outputLayout { };
    int m_inputRate { 0 };
    int m_inputFormat { -1 };
    int m_outputRate { 0 };
    int m_stream { -1 };
    size_t m_expectedFrames { 0 };
    Vector<Vector<float>> m_channels;
};

Decoder::~Decoder()
{
    swr_free(&m_resampler);
    av_channel_layout_uninit(&m_inputLayout);
    av_channel_layout_uninit(&m_outputLayout);
    av_frame_free(&m_frame);
    av_packet_free(&m_packet);
    avcodec_free_context(&m_codec);
    avformat_close_input(&m_format);
    // FFmpeg may have replaced the buffer it was given.
    if (m_io)
        av_freep(&m_io->buffer);
    avio_context_free(&m_io);
}

int Decoder::read(void* opaque, uint8_t* buffer, int size)
{
    auto& decoder = *static_cast<Decoder*>(opaque);
    auto rest = decoder.m_data.subspan(decoder.m_position);
    size_t count = std::min<size_t>(rest.size(), std::max(size, 0));
    if (!count)
        return AVERROR_EOF;
    memcpySpan(unsafeMakeSpan(buffer, count), rest.first(count));
    decoder.m_position += count;
    return static_cast<int>(count);
}

int64_t Decoder::seek(void* opaque, int64_t offset, int whence)
{
    auto& decoder = *static_cast<Decoder*>(opaque);
    int64_t size = decoder.m_data.size();
    CheckedInt64 target = offset;
    switch (whence & ~AVSEEK_FORCE) {
    case AVSEEK_SIZE:
        return size;
    case SEEK_SET:
        break;
    case SEEK_CUR:
        target += static_cast<int64_t>(decoder.m_position);
        break;
    case SEEK_END:
        target += size;
        break;
    default:
        return AVERROR(EINVAL);
    }
    if (target.hasOverflowed() || target.value() < 0 || target.value() > size)
        return AVERROR(EINVAL);
    decoder.m_position = static_cast<size_t>(target.value());
    return target.value();
}

bool Decoder::open()
{
    auto* buffer = static_cast<unsigned char*>(av_malloc(ioBufferSize));
    if (!buffer)
        return false;
    m_io = avio_alloc_context(buffer, ioBufferSize, 0, this, read, nullptr, seek);
    if (!m_io) {
        av_free(buffer);
        return false;
    }
    m_format = avformat_alloc_context();
    if (!m_format)
        return false;
    m_format->pb = m_io;
    if (avformat_open_input(&m_format, nullptr, nullptr, nullptr) < 0 || avformat_find_stream_info(m_format, nullptr) < 0)
        return false;
    const AVCodec* codec = nullptr;
    m_stream = av_find_best_stream(m_format, AVMEDIA_TYPE_AUDIO, -1, -1, &codec, 0);
    if (m_stream < 0 || !codec)
        return false;
    // A video's other streams are not read.
    for (unsigned i = 0; i < m_format->nb_streams; ++i) {
        if (static_cast<int>(i) != m_stream)
            m_format->streams[i]->discard = AVDISCARD_ALL;
    }
    m_codec = avcodec_alloc_context3(codec);
    m_packet = av_packet_alloc();
    m_frame = av_frame_alloc();
    return m_codec && m_packet && m_frame
        && avcodec_parameters_to_context(m_codec, m_format->streams[m_stream]->codecpar) >= 0
        && avcodec_open2(m_codec, codec, nullptr) >= 0;
}

RefPtr<AudioBus> Decoder::decode(float sampleRate)
{
    m_outputRate = lrintf(sampleRate);
    if (m_outputRate <= 0 || !open())
        return nullptr;
    // What the container says the result will be: too long fails before it
    // is decoded, and the channels make room for it at once.
    auto* stream = m_format->streams[m_stream];
    int64_t frames = 0;
    if (stream->duration > 0)
        frames = av_rescale_q(stream->duration, stream->time_base, AVRational { 1, m_outputRate });
    else if (m_format->duration > 0)
        frames = av_rescale(m_format->duration, m_outputRate, AV_TIME_BASE);
    if (frames > 0) {
        auto totalSamples = CheckedUint64(static_cast<uint64_t>(frames)) * static_cast<uint64_t>(std::max(stream->codecpar->ch_layout.nb_channels, 1));
        if (totalSamples.hasOverflowed() || totalSamples.value() > maximumSamples)
            return nullptr;
    }
    m_expectedFrames = std::max<int64_t>(frames, 0);

    while (av_read_frame(m_format, m_packet) >= 0) {
        bool decoded = m_packet->stream_index != m_stream || decodePacket(m_packet);
        av_packet_unref(m_packet);
        if (!decoded)
            return nullptr;
    }
    if (!decodePacket(nullptr) || !convert(nullptr) || m_channels.isEmpty() || m_channels[0].isEmpty())
        return nullptr;

    auto bus = AudioBus::create(m_channels.size(), m_channels[0].size());
    bus->setSampleRate(sampleRate);
    for (unsigned i = 0; i < m_channels.size(); ++i) {
        memcpySpan(bus->channel(i)->mutableSpan(), m_channels[i].span());
        m_channels[i] = { };
    }
    return bus;
}

// A packet the decoder refuses is left out, as a damaged frame would be.
bool Decoder::decodePacket(const AVPacket* packet)
{
    if (avcodec_send_packet(m_codec, packet) < 0)
        return true;
    while (avcodec_receive_frame(m_codec, m_frame) >= 0) {
        bool converted = convert(m_frame);
        av_frame_unref(m_frame);
        if (!converted)
            return false;
    }
    return true;
}

// Appends a frame to the channels, or, without one, what the resampler holds.
bool Decoder::convert(const AVFrame* frame)
{
    if (frame && (!m_resampler || m_inputRate != frame->sample_rate || m_inputFormat != frame->format
        || av_channel_layout_compare(&m_inputLayout, &frame->ch_layout))) {
        // The first frame's channels are kept; later frames with others (AAC
        // can change them) are mixed to them.
        if (m_channels.isEmpty()) {
            int channels = frame->ch_layout.nb_channels;
            if (channels <= 0 || channels > maximumChannels || av_channel_layout_copy(&m_outputLayout, &frame->ch_layout) < 0)
                return false;
            m_channels.resize(channels);
            for (auto& channel : m_channels)
                UNUSED_VARIABLE(channel.tryReserveCapacity(std::min(m_expectedFrames, maximumSamples / channels)));
        } else if (!convert(nullptr))
            return false;
        swr_free(&m_resampler);
        av_channel_layout_uninit(&m_inputLayout);
        if (swr_alloc_set_opts2(&m_resampler, &m_outputLayout, AV_SAMPLE_FMT_FLTP, m_outputRate,
            &frame->ch_layout, static_cast<AVSampleFormat>(frame->format), frame->sample_rate, 0, nullptr) < 0
            || swr_init(m_resampler) < 0 || av_channel_layout_copy(&m_inputLayout, &frame->ch_layout) < 0)
            return false;
        m_inputRate = frame->sample_rate;
        m_inputFormat = frame->format;
    }
    if (!m_resampler)
        return true;
    int samples = frame ? frame->nb_samples : 0;
    int capacity = swr_get_out_samples(m_resampler, samples);
    if (capacity <= 0)
        return !capacity;
    size_t length = m_channels[0].size();
    auto totalFrames = CheckedUint64(length) + static_cast<uint64_t>(capacity);
    auto totalSamples = totalFrames * static_cast<uint64_t>(m_channels.size());
    if (static_cast<size_t>(capacity) > maximumSamples || totalFrames.hasOverflowed() || totalSamples.hasOverflowed() || totalSamples.value() > maximumSamples)
        return false;
    std::array<uint8_t*, maximumChannels> planes;
    for (unsigned i = 0; i < m_channels.size(); ++i) {
        if (!m_channels[i].tryGrow(length + capacity))
            return false;
        planes[i] = reinterpret_cast<uint8_t*>(m_channels[i].mutableSpan().subspan(length).data());
    }
    int count = swr_convert(m_resampler, planes.data(), capacity, frame ? frame->extended_data : nullptr, samples);
    for (auto& channel : m_channels)
        channel.shrink(length + std::max(count, 0));
    return count >= 0;
}

} // namespace

RefPtr<AudioBus> createBusFromInMemoryAudioFile(std::span<const uint8_t> data, bool mixToMono, float sampleRate)
{
    RefPtr bus = Decoder(data).decode(sampleRate);
    if (bus && mixToMono)
        return AudioBus::createByMixingToMono(*bus);
    return bus;
}

// Resources are WAV files the system keeps in /audio: the HRTF panner's
// impulse responses, "Composite", where tools/build_native_webkit.py puts
// them. Without one the panner, finding no kernels, is silent.
RefPtr<AudioBus> AudioBus::loadPlatformResource(const char* name, float sampleRate)
{
    std::array<char, 64> path;
    int written = snprintf(path.data(), path.size(), "/audio/%s.wav", name);
    if (written < 0 || static_cast<size_t>(written) >= path.size())
        return nullptr;
    FILE* file = fopen(path.data(), "rb");
    if (!file)
        return nullptr;
    Vector<uint8_t> data;
    std::array<uint8_t, 16384> block;
    while (size_t count = fread(block.data(), 1, block.size(), file))
        data.append(std::span { block }.first(count));
    fclose(file);
    return createBusFromInMemoryAudioFile(data.span(), false, sampleRate);
}

} // namespace WebCore

#endif // ENABLE(WEB_AUDIO)
