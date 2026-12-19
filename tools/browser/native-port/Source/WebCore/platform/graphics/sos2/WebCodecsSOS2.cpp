#include "config.h"
#include "WebCodecsSOS2.h"

#if ENABLE(WEB_CODECS)

#include "AudioSampleFormat.h"
#include "PlatformRawAudioData.h"
#include "VideoDecoder.h"
#include "VideoFrameSOS2.h"
#include "WebCodecsAudioDataAlgorithms.h"
#include <climits>
#include <cmath>
#include <wtf/CheckedArithmetic.h>

WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
}
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END

namespace WebCore {

namespace {

// Audio a decoder made, or a page's AudioData: the samples one after another,
// planes (channels) whole one after another in the planar formats.
class RawAudioDataSOS2 final : public PlatformRawAudioData {
public:
    RawAudioDataSOS2(Vector<uint8_t>&& bytes, AudioSampleFormat format, size_t sampleRate, size_t channels, size_t frames, int64_t timestamp)
        : m_bytes(WTF::move(bytes))
        , m_format(format)
        , m_sampleRate(sampleRate)
        , m_channels(channels)
        , m_frames(frames)
        , m_timestamp(timestamp)
    {
    }

    static RefPtr<RawAudioDataSOS2> create(const AVFrame&, int64_t timestamp);
    std::span<uint8_t> bytes() { return m_bytes.mutableSpan(); }

private:
    constexpr MediaPlatformType platformType() const final { return MediaPlatformType::SOS2; }
    AudioSampleFormat format() const final { return m_format; }
    size_t sampleRate() const final { return m_sampleRate; }
    size_t numberOfChannels() const final { return m_channels; }
    size_t numberOfFrames() const final { return m_frames; }
    std::optional<uint64_t> duration() const final { return m_sampleRate ? std::optional<uint64_t> { static_cast<uint64_t>(m_frames) * 1000000 / m_sampleRate } : std::nullopt; }
    int64_t timestamp() const final { return m_timestamp; }
    size_t memoryCost() const final { return m_bytes.size(); }

    Vector<uint8_t> m_bytes;
    const AudioSampleFormat m_format;
    const size_t m_sampleRate;
    const size_t m_channels;
    const size_t m_frames;
    const int64_t m_timestamp;
};

RefPtr<RawAudioDataSOS2> RawAudioDataSOS2::create(const AVFrame& frame, int64_t timestamp)
{
    std::optional<AudioSampleFormat> format;
    switch (frame.format) {
    case AV_SAMPLE_FMT_U8:
        format = AudioSampleFormat::U8;
        break;
    case AV_SAMPLE_FMT_S16:
        format = AudioSampleFormat::S16;
        break;
    case AV_SAMPLE_FMT_S32:
        format = AudioSampleFormat::S32;
        break;
    case AV_SAMPLE_FMT_FLT:
        format = AudioSampleFormat::F32;
        break;
    case AV_SAMPLE_FMT_U8P:
        format = AudioSampleFormat::U8Planar;
        break;
    case AV_SAMPLE_FMT_S16P:
        format = AudioSampleFormat::S16Planar;
        break;
    case AV_SAMPLE_FMT_S32P:
        format = AudioSampleFormat::S32Planar;
        break;
    case AV_SAMPLE_FMT_FLTP:
        format = AudioSampleFormat::F32Planar;
        break;
    }
    int channels = frame.ch_layout.nb_channels;
    if (!format || channels <= 0 || frame.nb_samples <= 0 || frame.sample_rate <= 0 || !frame.extended_data)
        return nullptr;
    bool planar = !isAudioSampleFormatInterleaved(*format);
    auto planeBytes = CheckedSize(computeBytesPerSample(*format)) * static_cast<size_t>(frame.nb_samples) * static_cast<size_t>(planar ? 1 : channels);
    auto totalBytes = planeBytes * static_cast<size_t>(planar ? channels : 1);
    if (planeBytes.hasOverflowed() || totalBytes.hasOverflowed() || totalBytes.value() > (64u << 20))
        return nullptr;
    Vector<uint8_t> bytes;
    if (!bytes.tryReserveInitialCapacity(totalBytes.value()))
        return nullptr;
    for (int plane = 0; plane < (planar ? channels : 1); ++plane) {
        if (!frame.extended_data[plane])
            return nullptr;
        bytes.append(std::span<const uint8_t> { frame.extended_data[plane], planeBytes.value() });
    }
    return adoptRef(*new RawAudioDataSOS2(WTF::move(bytes), *format, static_cast<size_t>(frame.sample_rate), static_cast<size_t>(channels), static_cast<size_t>(frame.nb_samples), timestamp));
}

template<typename> struct EncodedType;
template<> struct EncodedType<VideoDecoder> {
    using Type = VideoDecoder::EncodedFrame;
};
template<> struct EncodedType<AudioDecoder> {
    using Type = AudioDecoder::EncodedData;
};

// FFmpeg decodes on the codec's thread as WebCodecs calls it, one thread a
// decoder: every frame goes to the output callback before the decode
// settles, as WebCodecs wants them in order.
template<typename Base>
class DecoderSOS2 final : public Base {
public:
    // Takes the context: opens it, or frees it.
    static RefPtr<DecoderSOS2> create(AVCodecContext* context, const AVCodec& codec, std::span<const uint8_t> description, typename Base::OutputCallback&& output)
    {
        context->pkt_timebase = AVRational { 1, 1000000 };
        if (!description.empty()) {
            if (description.size() > static_cast<size_t>(INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE)) {
                avcodec_free_context(&context);
                return nullptr;
            }
            context->extradata = static_cast<uint8_t*>(av_mallocz(description.size() + AV_INPUT_BUFFER_PADDING_SIZE));
            if (!context->extradata) {
                avcodec_free_context(&context);
                return nullptr;
            }
            memcpy(context->extradata, description.data(), description.size());
            context->extradata_size = static_cast<int>(description.size());
        }
        AVPacket* packet = av_packet_alloc();
        AVFrame* frame = av_frame_alloc();
        if (!packet || !frame || avcodec_open2(context, &codec, nullptr) < 0) {
            av_packet_free(&packet);
            av_frame_free(&frame);
            avcodec_free_context(&context);
            return nullptr;
        }
        return adoptRef(*new DecoderSOS2(context, packet, frame, WTF::move(output)));
    }

    ~DecoderSOS2() { close(); }

private:
    DecoderSOS2(AVCodecContext* context, AVPacket* packet, AVFrame* frame, typename Base::OutputCallback&& output)
        : m_context(context)
        , m_packet(packet)
        , m_frame(frame)
        , m_output(WTF::move(output))
    {
    }

    Ref<typename Base::DecodePromise> decode(typename EncodedType<Base>::Type&& encoded) final
    {
        bool decoded = m_context && encoded.data.size() <= static_cast<size_t>(INT_MAX) && av_new_packet(m_packet, static_cast<int>(encoded.data.size())) >= 0;
        if (decoded) {
            if (!encoded.data.empty())
                memcpy(m_packet->data, encoded.data.data(), encoded.data.size());
            m_packet->pts = encoded.timestamp;
            m_packet->duration = encoded.duration.value_or(0);
            if (encoded.isKeyFrame)
                m_packet->flags |= AV_PKT_FLAG_KEY;
            decoded = avcodec_send_packet(m_context, m_packet) >= 0 && receive();
            av_packet_unref(m_packet);
        }
        if (!decoded)
            return Base::DecodePromise::createAndReject(String { "Decoding failed"_s });
        return Base::DecodePromise::createAndResolve();
    }

    // Drains the decoder, which then takes packets again.
    Ref<GenericPromise> flush() final
    {
        if (m_context) {
            avcodec_send_packet(m_context, nullptr);
            receive();
            avcodec_flush_buffers(m_context);
        }
        return GenericPromise::createAndResolve();
    }

    void reset() final
    {
        if (m_context)
            avcodec_flush_buffers(m_context);
    }

    void close() final
    {
        avcodec_free_context(&m_context);
        av_packet_free(&m_packet);
        av_frame_free(&m_frame);
    }

    bool receive()
    {
        int result;
        while ((result = avcodec_receive_frame(m_context, m_frame)) >= 0) {
            bool output = this->output(*m_frame);
            av_frame_unref(m_frame);
            if (!output)
                return false;
        }
        return result == AVERROR(EAGAIN) || result == AVERROR_EOF;
    }

    bool output(const AVFrame& frame)
    {
        int64_t timestamp = frame.best_effort_timestamp != AV_NOPTS_VALUE ? frame.best_effort_timestamp : frame.pts;
        if constexpr (std::is_same_v<Base, VideoDecoder>) {
            RefPtr videoFrame = VideoFrameSOS2::create(frame, MediaTime(timestamp, 1000000));
            if (!videoFrame)
                return false;
            std::optional<uint64_t> duration;
            if (frame.duration > 0)
                duration = frame.duration;
            m_output(VideoDecoder::DecodedFrame { videoFrame.releaseNonNull(), timestamp, duration });
        } else {
            RefPtr data = RawAudioDataSOS2::create(frame, timestamp);
            if (!data)
                return false;
            m_output(AudioDecoder::DecodedData { data.releaseNonNull() });
        }
        return true;
    }

    AVCodecContext* m_context;
    AVPacket* m_packet;
    AVFrame* m_frame;
    typename Base::OutputCallback m_output;
};

// WebCodecs' codec strings (its codec registry) for what FFmpeg decodes here.
AVCodecID videoCodec(StringView codec)
{
    if (codec.startsWith("avc1."_s) || codec.startsWith("avc3."_s))
        return AV_CODEC_ID_H264;
    if (codec == "vp8"_s)
        return AV_CODEC_ID_VP8;
    if (codec.startsWith("vp09."_s))
        return AV_CODEC_ID_VP9;
    return AV_CODEC_ID_NONE;
}

AVCodecID audioCodec(StringView codec)
{
    // All AAC but xHE-AAC (mp4a.40.42).
    if (codec.startsWith("mp4a.40."_s))
        return codec == "mp4a.40.42"_s ? AV_CODEC_ID_NONE : AV_CODEC_ID_AAC;
    static constexpr std::pair<ASCIILiteral, AVCodecID> codecs[] = {
        { "mp3"_s, AV_CODEC_ID_MP3 }, { "opus"_s, AV_CODEC_ID_OPUS }, { "vorbis"_s, AV_CODEC_ID_VORBIS }, { "flac"_s, AV_CODEC_ID_FLAC },
        { "alaw"_s, AV_CODEC_ID_PCM_ALAW }, { "ulaw"_s, AV_CODEC_ID_PCM_MULAW }, { "pcm-u8"_s, AV_CODEC_ID_PCM_U8 },
        { "pcm-s16"_s, AV_CODEC_ID_PCM_S16LE }, { "pcm-s24"_s, AV_CODEC_ID_PCM_S24LE }, { "pcm-s32"_s, AV_CODEC_ID_PCM_S32LE },
        { "pcm-f32"_s, AV_CODEC_ID_PCM_F32LE },
    };
    for (auto& [name, id] : codecs) {
        if (codec == name)
            return id;
    }
    return AV_CODEC_ID_NONE;
}

} // namespace

void installWebCodecsSOS2()
{
    VideoDecoder::setCreatorCallback([](const String& codecName, const VideoDecoder::Config& config, VideoDecoder::CreateCallback&& callback, VideoDecoder::OutputCallback&& output) {
        auto id = videoCodec(codecName);
        const AVCodec* codec = id != AV_CODEC_ID_NONE ? avcodec_find_decoder(id) : nullptr;
        AVCodecContext* context = codec ? avcodec_alloc_context3(codec) : nullptr;
        RefPtr decoder = context ? DecoderSOS2<VideoDecoder>::create(context, *codec, config.description.span(), WTF::move(output)) : nullptr;
        if (!decoder) {
            callback(makeUnexpected(String { "Codec not supported"_s }));
            return;
        }
        callback(Ref<VideoDecoder> { decoder.releaseNonNull() });
    });
}

bool isAudioDecoderCodecSupportedSOS2(StringView codec)
{
    auto id = audioCodec(codec);
    return id != AV_CODEC_ID_NONE && avcodec_find_decoder(id);
}

Ref<AudioDecoder::CreatePromise> createAudioDecoderSOS2(const String& codecName, const AudioDecoder::Config& config, AudioDecoder::OutputCallback&& output)
{
    if (!config.sampleRate || config.sampleRate > 768000 || !config.numberOfChannels || config.numberOfChannels > 32)
        return AudioDecoder::CreatePromise::createAndReject(String { "Unsupported audio configuration"_s });
    auto id = audioCodec(codecName);
    const AVCodec* codec = id != AV_CODEC_ID_NONE ? avcodec_find_decoder(id) : nullptr;
    AVCodecContext* context = codec ? avcodec_alloc_context3(codec) : nullptr;
    if (context) {
        context->sample_rate = static_cast<int>(config.sampleRate);
        av_channel_layout_default(&context->ch_layout, static_cast<int>(config.numberOfChannels));
    }
    RefPtr decoder = context ? DecoderSOS2<AudioDecoder>::create(context, *codec, config.description.span(), WTF::move(output)) : nullptr;
    if (!decoder)
        return AudioDecoder::CreatePromise::createAndReject(String { "Codec not supported"_s });
    return AudioDecoder::CreatePromise::createAndResolve(Ref<AudioDecoder> { decoder.releaseNonNull() });
}

// PlatformRawAudioData's platform part (platform/audio/PlatformRawAudioData.cpp
// leaves it to SOS2): every one here is a RawAudioDataSOS2.

RefPtr<PlatformRawAudioData> PlatformRawAudioData::create(std::span<const uint8_t> data, AudioSampleFormat format, float sampleRate, int64_t timestamp, size_t frames, size_t channels)
{
    auto size = CheckedSize(computeBytesPerSample(format)) * frames * channels;
    if (!frames || !channels || !std::isfinite(sampleRate) || sampleRate < 1.0f ||
        sampleRate > static_cast<float>(1u << 31) || size.hasOverflowed() ||
        data.size() < size.value())
        return nullptr;
    return adoptRef(*new RawAudioDataSOS2(Vector<uint8_t> { data.first(size.value()) }, format, static_cast<size_t>(sampleRate), channels, frames, timestamp));
}

// copyElementCount samples from frameOffset into one plane of the
// destination, or all channels interleaved, converted to its format.
void PlatformRawAudioData::copyTo(std::span<uint8_t> destination, AudioSampleFormat destinationFormat, size_t planeIndex, std::optional<size_t> frameOffset, std::optional<size_t>, unsigned long copyElementCount)
{
    size_t channels = numberOfChannels();
    size_t frames = numberOfFrames();
    size_t offset = frameOffset.value_or(0);
    bool sourcePlanar = !isAudioSampleFormatInterleaved(format());
    bool destinationPlanar = !isAudioSampleFormatInterleaved(destinationFormat);
    auto source = audioElementSpan(format(), static_cast<RawAudioDataSOS2&>(*this).bytes());
    WTF::switchOn(audioElementSpan(destinationFormat, destination), [&](auto output) {
        using Sample = typename decltype(output)::value_type;
        WTF::switchOn(source, [&](auto input) {
            size_t count = std::min<size_t>(copyElementCount, output.size());
            for (size_t i = 0; i < count; ++i) {
                size_t frame = offset + (destinationPlanar ? i : i / channels);
                size_t channel = destinationPlanar ? planeIndex : i % channels;
                size_t index = sourcePlanar ? channel * frames + frame : frame * channels + channel;
                if (index >= input.size())
                    return;
                output[i] = convertAudioSample<Sample>(input[index]);
            }
        });
    });
}

} // namespace WebCore

#endif // ENABLE(WEB_CODECS)
