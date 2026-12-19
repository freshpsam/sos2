#include "config.h"
#include "GraphicsContextGLSOS2.h"

#if ENABLE(WEBGL)

#include "ANGLEHeaders.h"
#include "ANGLEUtilities.h"
#include "GLContext.h"
#include "PixelBuffer.h"
#include "VideoFrameSOS2.h"
#include <wtf/StdLibExtras.h>
#include <wtf/TZoneMallocInlines.h>

namespace WebCore {

WTF_MAKE_TZONE_ALLOCATED_IMPL(GraphicsContextGLSOS2);

// One ANGLE display for the page, made by the first WebGL context: ANGLE's
// OpenGL ES backend on the native surfaceless platform, which ANGLE's SOS2
// port serves from Mesa: freedreno on the phones' Adrenos, else softpipe
// (FunctionsEGL::getPlatformDisplay).
static EGLDisplay angleDisplay()
{
    static EGLDisplay display = [] {
        const EGLint attributes[] = {
            EGL_PLATFORM_ANGLE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_TYPE_OPENGLES_ANGLE,
            EGL_PLATFORM_ANGLE_DEVICE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_DEVICE_TYPE_EGL_ANGLE,
            EGL_PLATFORM_ANGLE_NATIVE_PLATFORM_TYPE_ANGLE, EGL_PLATFORM_SURFACELESS_MESA,
            EGL_NONE,
        };
        EGLDisplay display = EGL_GetPlatformDisplayEXT(EGL_PLATFORM_ANGLE_ANGLE, EGL_DEFAULT_DISPLAY, attributes);
        EGLint major, minor;
        if (display == EGL_NO_DISPLAY || !EGL_Initialize(display, &major, &minor))
            return EGL_NO_DISPLAY;
        return display;
    }();
    return display;
}

RefPtr<GraphicsContextGL> createWebProcessGraphicsContextGL(const GraphicsContextGLAttributes& attributes)
{
    // softpipe cannot multisample: a 4x drawing buffer would be stored
    // single-sampled and cost a resolve copy a frame (WebGL allows the hint
    // to be declined).
    auto sos2Attributes = attributes;
    sos2Attributes.antialias = false;
    return GraphicsContextGLSOS2::create(WTF::move(sos2Attributes));
}

RefPtr<GraphicsContextGLSOS2> GraphicsContextGLSOS2::create(GraphicsContextGLAttributes&& attributes)
{
    auto context = adoptRef(*new GraphicsContextGLSOS2(WTF::move(attributes)));
    if (!context->initialize())
        return nullptr;
    return context;
}

GraphicsContextGLSOS2::GraphicsContextGLSOS2(GraphicsContextGLAttributes&& attributes)
    : GraphicsContextGLANGLE(WTF::move(attributes))
{
}

// The base class's objects go here too, while this is still a
// GraphicsContextGLSOS2: makeContextCurrent() reaches its GLContextWrapper,
// which the base class's destructor would reach after this one ended.
GraphicsContextGLSOS2::~GraphicsContextGLSOS2()
{
    bool isCurrentContext = makeContextCurrent();
    if (isCurrentContext) {
        if (m_compositorFBO)
            GL_DeleteFramebuffers(1, &m_compositorFBO);
        if (m_compositorTexture)
            GL_DeleteTextures(1, &m_compositorTexture);

        GL_Disable(DEBUG_OUTPUT);
        if (m_texture)
            GL_DeleteTextures(1, &m_texture);
        auto attributes = contextAttributes();
        if (attributes.antialias) {
            GL_DeleteRenderbuffers(1, &m_multisampleColorBuffer);
            if (attributes.stencil || attributes.depth)
                GL_DeleteRenderbuffers(1, &m_multisampleDepthStencilBuffer);
            GL_DeleteFramebuffers(1, &m_multisampleFBO);
        } else {
            if ((attributes.stencil || attributes.depth) && m_depthStencilBuffer)
                GL_DeleteRenderbuffers(1, &m_depthStencilBuffer);
            if (m_preserveDrawingBufferTexture)
                GL_DeleteTextures(1, &m_preserveDrawingBufferTexture);
            if (m_preserveDrawingBufferFBO)
                GL_DeleteFramebuffers(1, &m_preserveDrawingBufferFBO);
        }
        GL_DeleteFramebuffers(1, &m_fbo);
    }

    if (m_displayObj != EGL_NO_DISPLAY) {
        for (auto* image : m_eglImages.values()) {
            bool result = EGL_DestroyImageKHR(m_displayObj, image);
            ASSERT_UNUSED(result, !!result);
        }
        for (auto* sync : m_eglSyncs.values()) {
            bool result = EGL_DestroySync(m_displayObj, sync);
            ASSERT_UNUSED(result, !!result);
        }
        if (isCurrentContext)
            EGL_MakeCurrent(m_displayObj, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (m_contextObj)
            EGL_DestroyContext(m_displayObj, m_contextObj);
        if (m_surfaceObj)
            EGL_DestroySurface(m_displayObj, m_surfaceObj);
    }
}

GraphicsContextGLANGLE::~GraphicsContextGLANGLE() = default;

bool GraphicsContextGLANGLE::makeContextCurrent()
{
    auto* context = static_cast<GraphicsContextGLSOS2*>(this);
    if (context->isCurrent())
        return true;
    if (EGL_MakeCurrent(m_displayObj, m_surfaceObj, m_surfaceObj, m_contextObj)) {
        context->didMakeContextCurrent();
        return true;
    }
    return false;
}

void GraphicsContextGLANGLE::checkGPUStatus()
{
}

void GraphicsContextGLANGLE::platformReleaseThreadResources()
{
}

bool GraphicsContextGLSOS2::platformInitializeContext()
{
    m_isForWebGL2 = contextAttributes().isWebGL2;
    m_displayObj = angleDisplay();
    if (m_displayObj == EGL_NO_DISPLAY)
        return false;

    const char* displayExtensions = EGL_QueryString(m_displayObj, EGL_EXTENSIONS);
    bool isSurfacelessContextSupported = GLContext::isExtensionSupported(displayExtensions, "EGL_KHR_surfaceless_context");
    EGLint configAttributes[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_DEPTH_SIZE, 0,
        EGL_STENCIL_SIZE, 0,
        EGL_NONE
    };
    EGLint numberConfigsReturned = 0;
    EGL_ChooseConfig(m_displayObj, configAttributes, &m_configObj, 1, &numberConfigsReturned);
    if (numberConfigsReturned != 1)
        return false;

    if (!isSurfacelessContextSupported) {
        static const EGLint pbufferAttributes[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
        m_surfaceObj = EGL_CreatePbufferSurface(m_displayObj, m_configObj, pbufferAttributes);
        if (m_surfaceObj == EGL_NO_SURFACE)
            return false;
    }

    EGL_BindAPI(EGL_OPENGL_ES_API);
    if (EGL_GetError() != EGL_SUCCESS)
        return false;

    Vector<EGLint> eglContextAttributes {
        EGL_CONTEXT_CLIENT_VERSION, m_isForWebGL2 ? 3 : 2,
        // WebGL's rules, its resources cleared at creation, no client arrays
        // and no objects created by binding.
        EGL_CONTEXT_WEBGL_COMPATIBILITY_ANGLE, EGL_TRUE,
        EGL_ROBUST_RESOURCE_INITIALIZATION_ANGLE, EGL_TRUE,
        EGL_CONTEXT_CLIENT_ARRAYS_ENABLED_ANGLE, EGL_FALSE,
        EGL_CONTEXT_BIND_GENERATES_RESOURCE_CHROMIUM, EGL_FALSE,
    };
    // ANGLE would make a WebGL 1 context ES 3 otherwise.
    if (!m_isForWebGL2)
        eglContextAttributes.appendList({ EGL_CONTEXT_OPENGL_BACKWARDS_COMPATIBLE_ANGLE, EGL_FALSE });
    eglContextAttributes.append(EGL_NONE);

    m_contextObj = EGL_CreateContext(m_displayObj, m_configObj, EGL_NO_CONTEXT, eglContextAttributes.span().data());
    if (m_contextObj == EGL_NO_CONTEXT)
        return false;
    return makeContextCurrent();
}

bool GraphicsContextGLSOS2::platformInitialize()
{
    GL_GenTextures(1, &m_compositorTexture);
    GL_GenFramebuffers(1, &m_compositorFBO);
    if (!m_compositorTexture || !m_compositorFBO)
        return false;
    ScopedRestoreTextureBinding restoreBinding(TEXTURE_BINDING_2D, TEXTURE_2D);
    GL_BindTexture(GL_TEXTURE_2D, m_compositorTexture);
    GL_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    GL_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    GL_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    GL_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return true;
}

bool GraphicsContextGLSOS2::reshapeDrawingBuffer()
{
    auto attributes = contextAttributes();
    const auto size = getInternalFramebufferSize();
    GLenum colorFormat = attributes.alpha ? GL_RGBA : GL_RGB;
    ScopedRestoreTextureBinding restoreBinding(TEXTURE_BINDING_2D, TEXTURE_2D);
    while (GL_GetError() != GL_NO_ERROR) { }
    for (GCGLuint texture : { m_compositorTexture, m_texture }) {
        GL_BindTexture(GL_TEXTURE_2D, texture);
        GL_TexImage2D(GL_TEXTURE_2D, 0, colorFormat, size.width(), size.height(), 0, colorFormat, GL_UNSIGNED_BYTE, nullptr);
        if (GL_GetError() != GL_NO_ERROR)
            return false;
    }
    m_isCompositorTextureInitialized = false;
    return true;
}

void GraphicsContextGLSOS2::prepareForDisplay()
{
    if (!makeContextCurrent())
        return;
    prepareTexture();

    // The finished frame becomes the compositor texture, and the other one
    // takes the next frame: the drawing buffer itself, or with
    // preserveDrawingBuffer the texture the drawing buffer is copied into.
    std::swap(m_texture, m_compositorTexture);
    m_isCompositorTextureInitialized = true;
    GL_BindFramebuffer(GL_FRAMEBUFFER, m_preserveDrawingBufferTexture ? m_preserveDrawingBufferFBO : m_fbo);
    GL_FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_texture, 0);
    if (m_isForWebGL2) {
        GL_BindFramebuffer(GL_DRAW_FRAMEBUFFER, m_state.boundDrawFBO);
        GL_BindFramebuffer(GL_READ_FRAMEBUFFER, m_state.boundReadFBO);
    } else
        GL_BindFramebuffer(GL_FRAMEBUFFER, m_state.boundDrawFBO);
}

RefPtr<PixelBuffer> GraphicsContextGLSOS2::readCompositedResults()
{
    // What the page shows is the frame last prepared for display, not the
    // drawing buffer, which the next frame may already have cleared.
    if (!m_isCompositorTextureInitialized || !makeContextCurrent())
        return nullptr;
    ScopedRestoreReadFramebufferBinding binding(m_isForWebGL2, m_state.boundReadFBO, m_compositorFBO);
    GL_FramebufferTexture2D(binding.framebufferTarget(), GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_compositorTexture, 0);
    return readPixelsForPaintResults();
}

#if ENABLE(MEDIA_STREAM) || ENABLE(WEB_CODECS)
// A canvas made into a VideoFrame: the pixels as painting reads them, rows
// turned top down.
RefPtr<VideoFrame> GraphicsContextGLSOS2::surfaceBufferToVideoFrame(SurfaceBuffer buffer)
{
    RefPtr pixels = buffer == SurfaceBuffer::DrawingBuffer ? readRenderingResultsForPainting() : readCompositedResults();
    if (!pixels || pixels->size().isEmpty())
        return nullptr;
    auto bytes = pixels->bytes();
    size_t rowBytes = static_cast<size_t>(pixels->size().width()) * 4;
    for (size_t top = 0, bottom = pixels->size().height() - 1; top < bottom; ++top, --bottom)
        std::swap_ranges(bytes.begin() + top * rowBytes, bytes.begin() + (top + 1) * rowBytes, bytes.begin() + bottom * rowBytes);
    auto attributes = contextAttributes();
    auto alphaType = !attributes.alpha ? kOpaque_SkAlphaType : attributes.premultipliedAlpha ? kPremul_SkAlphaType : kUnpremul_SkAlphaType;
    return VideoFrameSOS2::create(pixels.releaseNonNull(), alphaType);
}
#endif

bool GraphicsContextGLSOS2::makeCurrentImpl()
{
    return !!EGL_MakeCurrent(m_displayObj, m_surfaceObj, m_surfaceObj, m_contextObj);
}

bool GraphicsContextGLSOS2::unmakeCurrentImpl()
{
    return !!EGL_MakeCurrent(m_displayObj, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
}

unsigned GraphicsContextGLSOS2::glVersion() const
{
    if (!m_version) {
        if (const GLubyte* version = GL_GetString(GL_VERSION))
            m_version = GLContext::versionFromString(byteCast<char>(version));
    }
    return m_version;
}

} // namespace WebCore

#endif // ENABLE(WEBGL)
