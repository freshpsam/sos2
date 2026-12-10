#pragma once

#if ENABLE(WEBGL)

#include "GLContextWrapper.h"
#include "GraphicsContextGLANGLE.h"

namespace WebCore {

// WebGL on SOS2: ANGLE over Mesa, on the phones' Adrenos through freedreno
// and elsewhere (or if that does not start) on its software device,
// softpipe. The canvas is painted into its layer from the pixels
// readCompositedResults() reads back (CanvasRenderingContext::delegatesDisplay
// is false for WebGL on SOS2).
class GraphicsContextGLSOS2 final : public GLContextWrapper, public GraphicsContextGLANGLE {
    WTF_MAKE_TZONE_ALLOCATED(GraphicsContextGLSOS2);
public:
    static RefPtr<GraphicsContextGLSOS2> create(GraphicsContextGLAttributes&&);
    ~GraphicsContextGLSOS2();

    RefPtr<GraphicsLayerContentsDisplayDelegate> layerContentsDisplayDelegate() final { return nullptr; }
#if ENABLE(VIDEO)
    bool copyTextureFromVideoFrame(VideoFrame&, PlatformGLObject, GCGLenum, GCGLint, GCGLenum, GCGLenum, GCGLenum, bool, bool) final { return false; }
#endif
    RefPtr<PixelBuffer> readCompositedResults() final;
#if ENABLE(MEDIA_STREAM) || ENABLE(WEB_CODECS)
    RefPtr<VideoFrame> surfaceBufferToVideoFrame(SurfaceBuffer) final;
#endif
    bool reshapeDrawingBuffer() final;
    void prepareForDisplay() final;

private:
    explicit GraphicsContextGLSOS2(GraphicsContextGLAttributes&&);

    bool platformInitializeContext() final;
    bool platformInitialize() final;

    // GLContextWrapper
    GLContextWrapper::Type type() const final { return GLContextWrapper::Type::Angle; }
    bool makeCurrentImpl() final;
    bool unmakeCurrentImpl() final;
    unsigned glVersion() const final;

    // The frame last prepared for display, and a framebuffer to read it.
    GCGLuint m_compositorTexture { 0 };
    GCGLuint m_compositorFBO { 0 };
    bool m_isCompositorTextureInitialized { false };
    mutable unsigned m_version { 0 };
};

} // namespace WebCore

#endif // ENABLE(WEBGL)
