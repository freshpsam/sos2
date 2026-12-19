#include "config.h"
#include "VideoFrameSOS2.h"

#if ENABLE(VIDEO)

#include "NativeImage.h"
#include "PixelBuffer.h"
#include "PlaneLayout.h"
#include <climits>
#include <wtf/CheckedArithmetic.h>
#include <wtf/MathExtras.h>

WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkColorSpace.h>
#include <skia/core/SkImage.h>
#include <skia/core/SkPixmap.h>
extern "C" {
#include <libavutil/frame.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END

namespace WebCore {

namespace {

// FFmpeg's names for WebCodecs' pixel formats, in VideoPixelFormat's order.
constexpr AVPixelFormat avFormats[] = {
    AV_PIX_FMT_YUV420P, AV_PIX_FMT_YUVA420P, AV_PIX_FMT_YUV422P, AV_PIX_FMT_YUV444P, AV_PIX_FMT_NV12,
    AV_PIX_FMT_RGBA, AV_PIX_FMT_RGB0, AV_PIX_FMT_BGRA, AV_PIX_FMT_BGR0,
};

AVPixelFormat avFormat(VideoPixelFormat format)
{
    return avFormats[static_cast<size_t>(format)];
}

std::optional<VideoPixelFormat> videoPixelFormat(int format)
{
    // The full range variants have the same planes; the range is the frame's.
    if (format == AV_PIX_FMT_YUVJ420P)
        return VideoPixelFormat::I420;
    if (format == AV_PIX_FMT_YUVJ422P)
        return VideoPixelFormat::I422;
    if (format == AV_PIX_FMT_YUVJ444P)
        return VideoPixelFormat::I444;
    for (size_t i = 0; i < std::size(avFormats); ++i) {
        if (avFormats[i] == format)
            return static_cast<VideoPixelFormat>(i);
    }
    return std::nullopt;
}

// A plane's bytes a row and rows at a frame size, empty past the last plane.
IntSize planeSize(VideoPixelFormat format, IntSize size, unsigned plane)
{
    auto pixelFormat = avFormat(format);
    int linesizes[4];
    if (plane >= static_cast<unsigned>(av_pix_fmt_count_planes(pixelFormat)) || av_image_fill_linesizes(linesizes, pixelFormat, size.width()) < 0)
        return { };
    int rows = size.height();
    if (plane == 1 || plane == 2) {
        int shift = av_pix_fmt_desc_get(pixelFormat)->log2_chroma_h;
        rows = (rows + (1 << shift) - 1) >> shift;
    }
    return { linesizes[plane], rows };
}

PlatformVideoColorSpace frameColorSpace(const AVFrame& frame)
{
    PlatformVideoColorSpace space;
    switch (frame.color_primaries) {
    case AVCOL_PRI_BT709:
        space.primaries = PlatformVideoColorPrimaries::Bt709;
        break;
    case AVCOL_PRI_BT470BG:
        space.primaries = PlatformVideoColorPrimaries::Bt470bg;
        break;
    case AVCOL_PRI_SMPTE170M:
        space.primaries = PlatformVideoColorPrimaries::Smpte170m;
        break;
    default:
        break;
    }
    switch (frame.color_trc) {
    case AVCOL_TRC_BT709:
        space.transfer = PlatformVideoTransferCharacteristics::Bt709;
        break;
    case AVCOL_TRC_SMPTE170M:
        space.transfer = PlatformVideoTransferCharacteristics::Smpte170m;
        break;
    case AVCOL_TRC_IEC61966_2_1:
        space.transfer = PlatformVideoTransferCharacteristics::Iec6196621;
        break;
    default:
        break;
    }
    switch (frame.colorspace) {
    case AVCOL_SPC_BT709:
        space.matrix = PlatformVideoMatrixCoefficients::Bt709;
        break;
    case AVCOL_SPC_BT470BG:
        space.matrix = PlatformVideoMatrixCoefficients::Bt470bg;
        break;
    case AVCOL_SPC_SMPTE170M:
        space.matrix = PlatformVideoMatrixCoefficients::Smpte170m;
        break;
    case AVCOL_SPC_RGB:
        space.matrix = PlatformVideoMatrixCoefficients::Rgb;
        break;
    default:
        break;
    }
    if (frame.color_range != AVCOL_RANGE_UNSPECIFIED)
        space.fullRange = frame.color_range == AVCOL_RANGE_JPEG;
    return space;
}

void freePixels(const void* pixels, void*)
{
    fastFree(const_cast<void*>(pixels));
}

} // namespace

VideoFrameSOS2::VideoFrameSOS2(AVFrame* frame, PlatformImagePtr&& image, VideoPixelFormat format, IntSize size, const MediaTime& presentationTime, PlatformVideoColorSpace&& colorSpace)
    : VideoFrame(presentationTime, false, Rotation::None, WTF::move(colorSpace))
    , m_frame(frame)
    , m_image(WTF::move(image))
    , m_format(format)
    , m_size(size)
{
}

VideoFrameSOS2::~VideoFrameSOS2()
{
    av_frame_free(&m_frame);
}

RefPtr<VideoFrameSOS2> VideoFrameSOS2::create(const AVFrame& source, const MediaTime& presentationTime)
{
    if (source.width <= 0 || source.height <= 0 || source.width > 16384 || source.height > 16384)
        return nullptr;
    auto format = videoPixelFormat(source.format);
    AVFrame* frame = format ? av_frame_clone(&source) : av_frame_alloc();
    if (!frame)
        return nullptr;
    if (!format) {
        // 10-bit video, for one.
        format = VideoPixelFormat::I420;
        frame->format = AV_PIX_FMT_YUV420P;
        frame->width = source.width;
        frame->height = source.height;
        auto* converter = sws_getContext(source.width, source.height, static_cast<AVPixelFormat>(source.format), source.width, source.height, AV_PIX_FMT_YUV420P, SWS_POINT, nullptr, nullptr, nullptr);
        bool converted = converter && av_frame_get_buffer(frame, 0) >= 0 && av_frame_copy_props(frame, &source) >= 0
            && sws_scale(converter, source.data, source.linesize, 0, source.height, frame->data, frame->linesize) > 0;
        sws_freeContext(converter);
        if (!converted) {
            av_frame_free(&frame);
            return nullptr;
        }
    }
    return adoptRef(*new VideoFrameSOS2(frame, nullptr, *format, { source.width, source.height }, presentationTime, frameColorSpace(source)));
}

RefPtr<VideoFrameSOS2> VideoFrameSOS2::create(PlatformImagePtr&& image, const MediaTime& presentationTime, PlatformVideoColorSpace&& colorSpace)
{
    SkPixmap pixmap;
    if (!image || (!image->peekPixels(&pixmap) && (!(image = image->makeRasterImage(nullptr)) || !image->peekPixels(&pixmap))))
        return nullptr;
    auto colorType = pixmap.colorType();
    bool opaque = image->isOpaque();
    if ((colorType != kBGRA_8888_SkColorType && colorType != kRGBA_8888_SkColorType) || (!opaque && pixmap.alphaType() == kPremul_SkAlphaType)) {
        colorType = kBGRA_8888_SkColorType;
        auto info = SkImageInfo::Make(image->width(), image->height(), colorType, opaque ? kOpaque_SkAlphaType : kUnpremul_SkAlphaType, image->refColorSpace());
        size_t rowBytes = info.minRowBytes();
        size_t byteSize = info.computeByteSize(rowBytes);
        if (!rowBytes || SkImageInfo::ByteSizeOverflowed(byteSize))
            return nullptr;
        void* pixels = nullptr;
        if (!tryFastMalloc(byteSize).getValue(pixels))
            return nullptr;
        sk_sp<SkImage> copy;
        if (!image->readPixels(nullptr, info, pixels, rowBytes, 0, 0) || !(copy = SkImages::RasterFromPixmap(SkPixmap(info, pixels, rowBytes), freePixels, nullptr))) {
            fastFree(pixels);
            return nullptr;
        }
        image = WTF::move(copy);
    }
    auto format = colorType == kRGBA_8888_SkColorType ? (opaque ? VideoPixelFormat::RGBX : VideoPixelFormat::RGBA) : (opaque ? VideoPixelFormat::BGRX : VideoPixelFormat::BGRA);
    IntSize size { image->width(), image->height() };
    return adoptRef(*new VideoFrameSOS2(nullptr, WTF::move(image), format, size, presentationTime, WTF::move(colorSpace)));
}

RefPtr<VideoFrameSOS2> VideoFrameSOS2::create(Ref<PixelBuffer>&& buffer, SkAlphaType alphaType, PlatformVideoColorSpace&& colorSpace)
{
    auto pixelFormat = buffer->format().pixelFormat;
    if ((pixelFormat != PixelFormat::RGBA8 && pixelFormat != PixelFormat::BGRA8 && pixelFormat != PixelFormat::BGRX8) || buffer->size().isEmpty())
        return nullptr;
    auto info = SkImageInfo::Make(buffer->size().width(), buffer->size().height(), pixelFormat == PixelFormat::RGBA8 ? kRGBA_8888_SkColorType : kBGRA_8888_SkColorType,
        pixelFormat == PixelFormat::BGRX8 ? kOpaque_SkAlphaType : alphaType);
    SkPixmap pixmap(info, buffer->bytes().data(), info.minRowBytes());
    // The image holds the buffer.
    auto* context = &buffer.leakRef();
    auto image = SkImages::RasterFromPixmap(pixmap, [](const void*, void* buffer) {
        static_cast<PixelBuffer*>(buffer)->deref();
    }, context);
    if (!image) {
        context->deref();
        return nullptr;
    }
    return create(WTF::move(image), MediaTime::zeroTime(), WTF::move(colorSpace));
}

RefPtr<VideoFrameSOS2> VideoFrameSOS2::create(VideoPixelFormat format, std::span<const uint8_t> data, IntSize size, std::span<const ComputedPlaneLayout* const> layouts, PlatformVideoColorSpace&& colorSpace)
{
    if (size.width() <= 0 || size.height() <= 0 || size.width() > 16384 || size.height() > 16384)
        return nullptr;
    auto pixelFormat = avFormat(format);
    int planeCount = av_pix_fmt_count_planes(pixelFormat);
    if (planeCount <= 0 || layouts.size() != static_cast<size_t>(planeCount))
        return nullptr;
    AVFrame* frame = av_frame_alloc();
    if (!frame)
        return nullptr;
    frame->format = pixelFormat;
    frame->width = size.width();
    frame->height = size.height();
    if (av_frame_get_buffer(frame, 0) < 0) {
        av_frame_free(&frame);
        return nullptr;
    }
    // The layouts place the page's planes in data.
    for (unsigned i = 0; i < layouts.size(); ++i) {
        auto bytes = planeSize(format, size, i);
        if (bytes.isEmpty() || !frame->data[i] || frame->linesize[i] < bytes.width()) {
            av_frame_free(&frame);
            return nullptr;
        }
        for (int row = 0; row < bytes.height(); ++row) {
            auto offset = CheckedSize(layouts[i]->destinationOffset) + CheckedSize(static_cast<size_t>(row)) * layouts[i]->destinationStride;
            if (offset.hasOverflowed() || offset.value() > data.size() || data.size() - offset.value() < static_cast<size_t>(bytes.width())) {
                av_frame_free(&frame);
                return nullptr;
            }
            memcpy(frame->data[i] + static_cast<size_t>(row) * static_cast<size_t>(frame->linesize[i]), data.data() + offset.value(), bytes.width());
        }
    }
    return adoptRef(*new VideoFrameSOS2(frame, nullptr, format, size, MediaTime::zeroTime(), WTF::move(colorSpace)));
}

Ref<VideoFrame> VideoFrameSOS2::clone()
{
    return adoptRef(*new VideoFrameSOS2(m_frame ? av_frame_clone(m_frame) : nullptr, PlatformImagePtr { m_image }, m_format, m_size, presentationTime(), PlatformVideoColorSpace { colorSpace() }));
}

const uint8_t* VideoFrameSOS2::plane(unsigned index, size_t& stride, IntSize& bytes) const
{
    bytes = planeSize(m_format, m_size, index);
    if (bytes.isEmpty())
        return nullptr;
    if (m_image) {
        SkPixmap pixmap;
        if (!m_image->peekPixels(&pixmap))
            return nullptr;
        stride = pixmap.rowBytes();
        return static_cast<const uint8_t*>(pixmap.addr());
    }
    if (!m_frame || m_frame->linesize[index] < 0)
        return nullptr;
    stride = static_cast<size_t>(m_frame->linesize[index]);
    return m_frame->data[index];
}

RefPtr<NativeImage> VideoFrameSOS2::nativeImage() const
{
    if (m_image)
        return NativeImage::create(PlatformImagePtr { m_image });
    if (!m_frame)
        return nullptr;
    int width = m_size.width(), height = m_size.height();
    if (width <= 0 || height <= 0 || width > 16384 || height > 16384)
        return nullptr;
    bool alpha = m_format == VideoPixelFormat::I420A || m_format == VideoPixelFormat::RGBA || m_format == VideoPixelFormat::BGRA;
    auto info = SkImageInfo::Make(width, height, kBGRA_8888_SkColorType, alpha ? kUnpremul_SkAlphaType : kOpaque_SkAlphaType, SkColorSpace::MakeSRGB());
    size_t minRow = info.minRowBytes();
    if (!minRow || minRow > static_cast<size_t>(INT_MAX) - 128)
        return nullptr;
    // FFmpeg's SIMD converters write rows in whole blocks of up to 32 pixels,
    // past a narrow frame's width: rows of whole blocks keep them in the buffer.
    size_t rowBytes = roundUpToMultipleOf<128>(minRow);
    CheckedSize totalBytes = CheckedSize(rowBytes) * static_cast<size_t>(height);
    if (rowBytes > static_cast<size_t>(INT_MAX) || totalBytes.hasOverflowed())
        return nullptr;
    auto* converter = sws_getContext(width, height, avFormat(m_format), width, height, AV_PIX_FMT_BGRA, SWS_POINT, nullptr, nullptr, nullptr);
    if (!converter)
        return nullptr;
    // As the renderer converts: HD video without a matrix is BT.709.
    auto& space = colorSpace();
    bool bt709 = space.matrix ? *space.matrix == PlatformVideoMatrixCoefficients::Bt709 : height > 576;
    sws_setColorspaceDetails(converter, sws_getCoefficients(bt709 ? SWS_CS_ITU709 : SWS_CS_DEFAULT), space.fullRange.value_or(false), sws_getCoefficients(SWS_CS_DEFAULT), 1, 0, 1 << 16, 1 << 16);
    void* buffer = nullptr;
    if (!tryFastMalloc(totalBytes.value()).getValue(buffer)) {
        sws_freeContext(converter);
        return nullptr;
    }
    auto* pixels = static_cast<uint8_t*>(buffer);
    uint8_t* planes[4] = { pixels, nullptr, nullptr, nullptr };
    int strides[4] = { static_cast<int>(rowBytes), 0, 0, 0 };
    sws_scale(converter, m_frame->data, m_frame->linesize, 0, height, planes, strides);
    sws_freeContext(converter);
    auto image = SkImages::RasterFromPixmap(SkPixmap(info, pixels, rowBytes), freePixels, nullptr);
    if (!image) {
        fastFree(pixels);
        return nullptr;
    }
    return NativeImage::create(WTF::move(image));
}

// VideoFrame's platform part (platform/VideoFrame.cpp leaves it to SOS2).

RefPtr<VideoFrame> VideoFrame::fromNativeImage(NativeImage& image)
{
    return VideoFrameSOS2::create(PlatformImagePtr { image.platformImage() });
}

RefPtr<VideoFrame> VideoFrame::createFromPixelBuffer(Ref<PixelBuffer>&& buffer, PlatformVideoColorSpace&& colorSpace)
{
    auto alphaType = buffer->format().alphaFormat == AlphaPremultiplication::Premultiplied ? kPremul_SkAlphaType : kUnpremul_SkAlphaType;
    return VideoFrameSOS2::create(WTF::move(buffer), alphaType, WTF::move(colorSpace));
}

static RefPtr<VideoFrame> createFromPlanes(VideoPixelFormat format, std::span<const uint8_t> data, size_t width, size_t height, std::initializer_list<const ComputedPlaneLayout*> layouts, PlatformVideoColorSpace&& colorSpace)
{
    if (!width || !height || width > static_cast<size_t>(INT_MAX) || height > static_cast<size_t>(INT_MAX))
        return nullptr;
    return VideoFrameSOS2::create(format, data, { static_cast<int>(width), static_cast<int>(height) }, std::span { layouts.begin(), layouts.size() }, WTF::move(colorSpace));
}

RefPtr<VideoFrame> VideoFrame::createNV12(std::span<const uint8_t> data, size_t width, size_t height, const ComputedPlaneLayout& y, const ComputedPlaneLayout& uv, PlatformVideoColorSpace&& colorSpace)
{
    return createFromPlanes(VideoPixelFormat::NV12, data, width, height, { &y, &uv }, WTF::move(colorSpace));
}

RefPtr<VideoFrame> VideoFrame::createRGBA(std::span<const uint8_t> data, size_t width, size_t height, const ComputedPlaneLayout& plane, PlatformVideoColorSpace&& colorSpace)
{
    return createFromPlanes(VideoPixelFormat::RGBA, data, width, height, { &plane }, WTF::move(colorSpace));
}

RefPtr<VideoFrame> VideoFrame::createBGRA(std::span<const uint8_t> data, size_t width, size_t height, const ComputedPlaneLayout& plane, PlatformVideoColorSpace&& colorSpace)
{
    return createFromPlanes(VideoPixelFormat::BGRA, data, width, height, { &plane }, WTF::move(colorSpace));
}

RefPtr<VideoFrame> VideoFrame::createI420(std::span<const uint8_t> data, size_t width, size_t height, const ComputedPlaneLayout& y, const ComputedPlaneLayout& u, const ComputedPlaneLayout& v, PlatformVideoColorSpace&& colorSpace)
{
    return createFromPlanes(VideoPixelFormat::I420, data, width, height, { &y, &u, &v }, WTF::move(colorSpace));
}

RefPtr<VideoFrame> VideoFrame::createI420A(std::span<const uint8_t> data, size_t width, size_t height, const ComputedPlaneLayout& y, const ComputedPlaneLayout& u, const ComputedPlaneLayout& v, const ComputedPlaneLayout& a, PlatformVideoColorSpace&& colorSpace)
{
    return createFromPlanes(VideoPixelFormat::I420A, data, width, height, { &y, &u, &v, &a }, WTF::move(colorSpace));
}

RefPtr<VideoFrame> VideoFrame::createI422(std::span<const uint8_t> data, size_t width, size_t height, const ComputedPlaneLayout& y, const ComputedPlaneLayout& u, const ComputedPlaneLayout& v, PlatformVideoColorSpace&& colorSpace)
{
    return createFromPlanes(VideoPixelFormat::I422, data, width, height, { &y, &u, &v }, WTF::move(colorSpace));
}

RefPtr<VideoFrame> VideoFrame::createI444(std::span<const uint8_t> data, size_t width, size_t height, const ComputedPlaneLayout& y, const ComputedPlaneLayout& u, const ComputedPlaneLayout& v, PlatformVideoColorSpace&& colorSpace)
{
    return createFromPlanes(VideoPixelFormat::I444, data, width, height, { &y, &u, &v }, WTF::move(colorSpace));
}

// The layouts say where each plane's part goes; the format is the frame's,
// but for alpha a page asked to discard.
void VideoFrame::copyTo(std::span<uint8_t> destination, VideoPixelFormat, Vector<ComputedPlaneLayout>&& layouts, CopyCallback&& callback)
{
    auto& frame = static_cast<const VideoFrameSOS2&>(*this);
    Vector<PlaneLayout> planes;
    for (unsigned i = 0; i < layouts.size(); ++i) {
        auto& layout = layouts[i];
        size_t stride = 0;
        IntSize bytes;
        auto* source = frame.plane(i, stride, bytes);
        auto sourceBottom = CheckedSize(layout.sourceTop) + layout.sourceHeight;
        auto sourceRight = CheckedSize(layout.sourceLeftBytes) + layout.sourceWidthBytes;
        if (!source || sourceBottom.hasOverflowed() || sourceBottom.value() > static_cast<size_t>(bytes.height())
            || sourceRight.hasOverflowed() || sourceRight.value() > static_cast<size_t>(bytes.width())
            || sourceRight.value() > stride)
            return callback({ });
        for (size_t row = 0; row < layout.sourceHeight; ++row) {
            auto offset = CheckedSize(layout.destinationOffset) + CheckedSize(row) * layout.destinationStride;
            auto sourceOffset = (CheckedSize(layout.sourceTop) + row) * stride + layout.sourceLeftBytes;
            if (offset.hasOverflowed() || sourceOffset.hasOverflowed()
                || offset.value() > destination.size() || destination.size() - offset.value() < layout.sourceWidthBytes)
                return callback({ });
            memcpy(destination.data() + offset.value(), source + sourceOffset.value(), layout.sourceWidthBytes);
        }
        planes.append({ layout.destinationOffset, layout.destinationStride });
    }
    callback(WTF::move(planes));
}

RefPtr<NativeImage> VideoFrame::copyNativeImage() const
{
    return static_cast<const VideoFrameSOS2&>(*this).nativeImage();
}

bool VideoFrame::is10bits() const
{
    return false;
}

} // namespace WebCore

#endif // ENABLE(VIDEO)
