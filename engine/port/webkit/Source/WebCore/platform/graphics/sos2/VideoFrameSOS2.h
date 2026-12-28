#pragma once

#include "IntSize.h"
#include "PlatformImage.h"
#include "VideoFrame.h"

struct AVFrame;

namespace WebCore {

class PixelBuffer;

// A video frame in memory, as WebCodecs and canvases use them: an FFmpeg
// frame (decoded, or copied in from a page's buffers) or a raster image (a
// canvas, an image, the media player's frame shown), in one of WebCodecs'
// pixel formats, which pixelFormat() gives as its VideoPixelFormat value.
// Every VideoFrame on SOS2 is one.
class VideoFrameSOS2 final : public VideoFrame {
public:
    // Shares the frame's buffers; a frame in a format WebCodecs has no name
    // for is converted to I420.
    static RefPtr<VideoFrameSOS2> create(const AVFrame&, const MediaTime& presentationTime);
    // Shares an opaque or unpremultiplied image's pixels; others are copied
    // unpremultiplied, as WebCodecs' RGB formats are.
    static RefPtr<VideoFrameSOS2> create(PlatformImagePtr&&, const MediaTime& presentationTime = MediaTime::zeroTime(), PlatformVideoColorSpace&& = { });
    // A canvas's or WebGL's pixels, rows top down.
    static RefPtr<VideoFrameSOS2> create(Ref<PixelBuffer>&&, SkAlphaType, PlatformVideoColorSpace&& = { });
    // A page's planes (VideoFrame's createI420() and the like).
    static RefPtr<VideoFrameSOS2> create(VideoPixelFormat, std::span<const uint8_t>, IntSize, std::span<const ComputedPlaneLayout* const>, PlatformVideoColorSpace&&);
    ~VideoFrameSOS2();

    // A plane's first row, with its stride, and its size in bytes and rows.
    const uint8_t* plane(unsigned, size_t& stride, IntSize& bytes) const;
    RefPtr<NativeImage> nativeImage() const;

private:
    struct FreeFrame {
        void operator()(AVFrame*) const;
    };
    using FramePtr = std::unique_ptr<AVFrame, FreeFrame>;

    VideoFrameSOS2(FramePtr&&, PlatformImagePtr&&, VideoPixelFormat, IntSize, const MediaTime&, PlatformVideoColorSpace&&);

    IntSize presentationSize() const final { return m_size; }
    uint32_t pixelFormat() const final { return static_cast<uint32_t>(m_format); }
    Ref<VideoFrame> clone() final;

    const FramePtr m_frame;
    const PlatformImagePtr m_image;
    const VideoPixelFormat m_format;
    const IntSize m_size;
};

} // namespace WebCore
