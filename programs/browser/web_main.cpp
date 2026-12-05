#include "config.h"
#include <WebCore/Document.h>
#include <WebCore/DocumentFullscreen.h>
#include <WebCore/DocumentView.h>
#include <WebCore/EmptyClients.h>
#include <WebCore/FontRenderOptions.h>
#include <WebCore/FrameLoader.h>
#include <WebCore/FrameLoadRequest.h>
#include <WebCore/KeyframeEffect.h>
#include <WebCore/GraphicsContextSkia.h>
#include <WebCore/LocalFrame.h>
#include <WebCore/LocalFrameInlines.h>
#include <WebCore/LocalFrameView.h>
#include <WebCore/MemoryRelease.h>
#include <WebCore/PaintPhase.h>
#include <WebCore/Page.h>
#include <WebCore/PageConfiguration.h>
#include <WebCore/ProcessWarming.h>
#include <WebCore/ProcessCapabilities.h>
#include <WebCore/ScriptController.h>
#include <WebCore/Settings.h>
#include <WebCore/WebAnimation.h>
#include <WebCore/Region.h>
#include <WebCore/RenderLayer.h>
#include <WebCore/RenderLayerCompositor.h>
#include <WebCore/PlatformScreenSOS2.h>
#include <WebCore/RenderView.h>
#include <WebCore/Scrollbar.h>
#include <pal/SessionID.h>
#include <JavaScriptCore/InitializeThreading.h>
#include <JavaScriptCore/Options.h>
#include <wtf/MainThread.h>
#include <wtf/RunLoop.h>
#include <wtf/text/WTFString.h>
#include <skia/core/SkSurface.h>
#include <skia/core/SkCanvas.h>
#include <skia/core/SkImage.h>
#include <sos2/services.h>
#include <bmalloc/mimalloc.h>
#include <time.h>
#include <algorithm>
#include <atomic>
#include <thread>
#include <vector>
#include "MediaRendererSOS2.h"
#include "web_input.h"
#include "web_storage.h"
#include "web_browser.h"
#include "web_workers.h"
#include "web_clock.h"
#include "web_damage.h"
#include "web_scrolling.h"
#include "web_compositor.h"
#include "web_gpu.h"
#include "web_gpu_compositor.h"
#include "http_client.h"
#include "web_bar.h"

namespace SOS2 {
void installPlatformStrategies();
void configureNavigation(WebCore::PageConfiguration &);
void configureNetwork(WebCore::PageConfiguration &);
}

using namespace WebCore;
using namespace WTF;
using SOS2::microseconds;
// The page's surface: as wide as the screen (SYS_SURFACE_WIDTH), WEB_HEIGHT
// tall. The side bar (web_bar.h) has its left columns and the page's view the
// rest, pageWidth of them: the view's pixels lie in the surface's rows, which
// are surfaceWidth apart, so everything below works in the view's own
// coordinates and only presenting adds the bar's width.
static const unsigned surfaceWidth = sos2_surface_width(), pageWidth = SOS2::viewWidth(),
                      pageHeight = WEB_HEIGHT;

// Presents rectangles of the view from its pixels, as sos2_present_frame does
// the surface's.
static int presentView(const uint32_t *pixels, user_pixel_scroll scroll, user_pixel_rect *rects,
                       unsigned count) {
    if (scroll.rect.width) scroll.rect.x += SOS2::barWidth;
    for (unsigned i = 0; i < count; ++i) rects[i].x += SOS2::barWidth;
    return sos2_present_frame(pixels - SOS2::barWidth, &scroll, rects, count);
}

// The page's compositors: WebKit's when the page paints on the GPU, else the
// CPU one. The choice is made once, before WebCore creates any layer.
struct Compositors {
    SOS2::LayerCompositor cpu{pageWidth, pageHeight};
    std::unique_ptr<SOS2::GPUCompositor> gpu;
    SOS2::Compositor *current = &cpu;

    bool usesGPU() const { return gpu && current == gpu.get(); }
};

// A blending layer can share a backing with an ancestor while its backdrop
// lives in another backing. WebCore needs the whole page to blend it correctly.
static bool needsBlendFallback(Page &page) {
    for (RefPtr<Frame> frame = &page.mainFrame(); frame; frame = frame->tree().traverseNext()) {
        auto *local = dynamicDowncast<LocalFrame>(*frame);
        auto *view = local ? local->contentRenderer() : nullptr;
        for (auto *layer = view ? view->layer() : nullptr; layer;) {
            if (layer->blendMode() != BlendMode::Normal) return true;
            if (auto *child = layer->firstChild()) {
                layer = child;
                continue;
            }
            while (layer && !layer->nextSibling()) layer = layer->parent();
            if (layer) layer = layer->nextSibling();
        }
    }
    return false;
}

static void setLayerCompositing(Page &page, bool enabled) {
    page.settings().setAcceleratedCompositingEnabled(enabled);
    for (RefPtr<Frame> frame = &page.mainFrame(); frame; frame = frame->tree().traverseNext()) {
        auto *local = dynamicDowncast<LocalFrame>(*frame);
        auto *view = local ? local->contentRenderer() : nullptr;
        auto *root = view ? view->layer() : nullptr;
        if (!root) continue;
        // Re-evaluate even unchanged layers, such as a will-change element.
        // With no backing, WebCore only starts the traversal for a dirty child.
        root->setDescendantsNeedCompositingRequirementsTraversal();
        if (auto *child = root->firstChild()) child->setNeedsPostLayoutCompositingUpdate();
        view->compositor().updateCompositingLayers(CompositingUpdateType::AfterStyleChange);
    }
}

// Once WebCore drops its layers, hand compositor animations back to the page
// thread so that direct painting uses the current transform, opacity and filters.
static void handBackAcceleratedAnimations(Page &page) {
    for (RefPtr<Frame> frame = &page.mainFrame(); frame; frame = frame->tree().traverseNext()) {
        auto *local = dynamicDowncast<LocalFrame>(*frame);
        RefPtr document = local ? local->document() : nullptr;
        if (!document) continue;
        for (auto &animation : document->getAnimations()) {
            auto *effect = dynamicDowncast<KeyframeEffect>(animation->effect());
            if (effect && effect->isRunningAccelerated())
                effect->effectStackNoLongerAllowsAcceleration();
        }
    }
}

// A page's memory as SOS2 counts it (sos2_memory_info): what it maps, and
// what it may still map, the smaller of what its quota leaves and what the
// system's pool has free. WebKit's own pressure handler does not run here
// (ENABLE_PERIODIC_MEMORY_MONITOR is off), so the loop looks every 2 s, and
// with under 64 MiB left WebCore releases what it would under the system's
// pressure: caches, decoded images, compiled code, then a full collection.
// mimalloc keeps what is freed (main sets no purge) for reuse, and the
// collector's blocks are unmapped. A page that stays large without growing
// is left alone: another release waits until it maps 32 MiB more or has
// under 16 MiB left. Once 64 MiB are free again, the next shortage releases
// without that wait. Releases come at most every 10 s.
static void relieveMemory() {
    static MonotonicTime nextCheck, nextRelease;
    static unsigned releasedAt;
    auto now = MonotonicTime::now();
    if (now < nextCheck) return;
    nextCheck = now + 2_s;
    user_memory_info info;
    if (sos2_memory_info(&info) < 0) return;
    uint64_t left = uint64_t(info.available_pages) * info.page_size;
    if (left >= 64 * MB) {
        releasedAt = 0;
        return;
    }
    if (now < nextRelease) return;
    if (left >= 16 * MB && releasedAt && info.current_pages < releasedAt + 32 * MB / info.page_size)
        return;
    nextRelease = now + 10_s;
    releaseMemory(Critical::Yes, Synchronous::Yes);
    releasedAt = sos2_memory_info(&info) < 0 ? 0 : info.current_pages;
}

// A flattened paint leaves out the frame's scrollbars when WebCore keeps them
// in layers of their own, as it does once the page composites. Paint them as
// ScrollView::paint would; the main frame's view sits at the origin.
static void paintLayeredScrollbars(LocalFrameView &view, GraphicsContext &context,
                                   const IntRect &rect) {
    if (view.scrollbarsSuppressed()) return;
    bool layered = false;
    if (auto *bar = view.horizontalScrollbar(); bar && view.layerForHorizontalScrollbar()) {
        bar->paint(context, rect);
        layered = true;
    }
    if (auto *bar = view.verticalScrollbar(); bar && view.layerForVerticalScrollbar()) {
        bar->paint(context, rect);
        layered = true;
    }
    if (layered && !view.scrollCornerRect().isEmpty())
        view.paintScrollCorner(context, view.scrollCornerRect());
}

struct FrameSchedule {
    Region damage{IntRect(0, 0, pageWidth, pageHeight)};
    IntRect presentation;
    uint32_t *pixels = nullptr;
    user_pixel_scroll presentScroll{};
    bool multipleScrolls = false;
    SkSurface *surface = nullptr;
    SOS2::GPURaster *gpu = nullptr; // paints when set; pixels then hold readbacks

    // GPU frames go to the compositor; pixels go stale.
    bool gpuPresents() const { return gpu && gpu->canPresent(); }

    uint64_t refineAfter = 0;
    bool copiedSincePaint = false;
    bool painting = false;
    bool updatePending = true;

    static IntRect clip(const IntRect &rect) {
        return intersection(rect, IntRect(0, 0, pageWidth, pageHeight));
    }

    bool hasDamage() const { return !damage.isEmpty() || !presentation.isEmpty(); }

    void boundDamage() {
        if (damage.gridSize() > 128) damage = Region(damage.bounds());
    }

    void invalidate(const IntRect &rect) {
        damage.unite(Region(clip(rect)));
        boundDamage();
    }

    void scroll(const IntSize &delta, const IntRect &scrollRect, const IntRect &clipRect) {
        auto rect = clip(intersection(scrollRect, clipRect));
        if (rect.isEmpty() || delta.isZero()) return;
        presentation.unite(rect);
        if (!pixels || painting) {
            invalidate(rect);
            return;
        }
        SOS2::PixelDamage area{unsigned(rect.x()), unsigned(rect.y()), unsigned(rect.width()),
                               unsigned(rect.height())};
        // GPU frames keep no pixel buffer: only the surface moves, and the
        // compositor copies the whole scroll rectangle from it.
        if (!gpuPresents()) surface->notifyContentWillChange(SkSurface::kRetain_ContentChangeMode);
        auto copied = gpuPresents() ? SOS2::scrollDestination(pageWidth, pageHeight, area,
                                                              delta.width(), delta.height())
                                    : SOS2::scrollPixels(pixels, surfaceWidth, pageWidth,
                                                         pageHeight, area, delta.width(),
                                                         delta.height());
        if (!copied.width) {
            invalidate(rect);
            return;
        }
        if (gpu)
            gpu->scroll(IntRect(copied.x, copied.y, copied.width, copied.height), delta.width(),
                        delta.height());
        // A frame may retain one scroll. Multiple callbacks fall back to exact
        // patches against the unmodified presentation reference, preserving
        // ordering even for overlapping or nested scroll rectangles.
        // GPU frames need none.
        if (!gpuPresents()) {
            if (presentScroll.rect.width) multipleScrolls = true;
            else
                presentScroll = {
                    {area.x, area.y, area.width, area.height}, delta.width(), delta.height()};
        }
        // Pending content damage moves with the copied pixels. Preserve damage
        // outside the scroll clip and repaint newly exposed strips separately.
        Region bounds(rect), moved(damage);
        moved.intersect(bounds);
        damage.subtract(bounds);
        moved.translate(delta);
        moved.intersect(bounds);
        damage.unite(moved);
        Region exposed(bounds);
        exposed.subtract(Region(IntRect(copied.x, copied.y, copied.width, copied.height)));
        damage.unite(exposed);
        boundDamage();
        copiedSincePaint = true;
        refineAfter = 0;
    }

    // Composited pages redraw moved layers themselves; the scroll only tells the
    // kernel which presented pixels to reuse, keeping the patches small.
    void hintScroll(const IntSize &delta, const IntRect &scrollRect, const IntRect &clipRect) {
        auto rect = clip(intersection(scrollRect, clipRect));
        if (rect.isEmpty() || delta.isZero()) return;
        if (presentScroll.rect.width) multipleScrolls = true;
        else
            presentScroll = {{unsigned(rect.x()), unsigned(rect.y()), unsigned(rect.width()),
                              unsigned(rect.height())},
                             delta.width(),
                             delta.height()};
    }
};

// Shows a playing video's new frames while the main thread runs the page's
// scripts, which on a busy page (YouTube's watch page on the Nexus 5) leave
// it few composites: draws each frame where the last composite left the
// video (SOS2::VideoPresentation), blends the layers above it there, and
// presents that rectangle. Only for the CPU compositor drawing into the
// pixel buffer. Never destroyed: its thread may run as the process ends.
class VideoPresenter {
public:
    VideoPresenter(SOS2::LayerCompositor &compositor, SkSurface &surface, uint32_t *pixels,
                   uint32_t *presented)
        : m_compositor(compositor), m_surface(surface), m_pixels(pixels), m_presented(presented) {
        std::thread([this] { run(); }).detach();
    }

    // While the page shows and paints into the pixel buffer.
    void setEnabled(bool enabled) {
        if (m_enabled.exchange(enabled, std::memory_order_relaxed) == enabled || !enabled) return;
        SOS2::presentationsMade.fetch_add(1, std::memory_order_release);
        SOS2::presentationsMade.notify_all();
    }

private:
    // Without a presentation to show, it sleeps until the next one.
    void run() {
        for (;;) {
            unsigned made = SOS2::presentationsMade.load(std::memory_order_acquire);
            bool valid = false, playing = false;
            if (m_enabled.load(std::memory_order_relaxed)) {
                std::lock_guard lock(SOS2::surfaceLock());
                valid = m_compositor.presentation().valid;
                if (valid) playing = presentFrame();
            }
            if (!valid) {
                SOS2::presentationsMade.wait(made, std::memory_order_acquire);
                continue;
            }
            // A quarter of a display frame while a video plays.
            struct timespec delay = {0, (playing ? 4 : 20) * 1000000L};
            nanosleep(&delay, nullptr);
        }
    }

    // Under the surface lock, with a valid presentation. True while the
    // video's time goes on.
    bool presentFrame() {
        auto &p = m_compositor.presentation();
        auto &renderer = *p.renderer;
        renderer.advance();
        bool playing = renderer.timeIsProgressing();
        auto frame = renderer.currentFrame();
        auto image = frame && frame != p.shown ? frame->platformImage() : nullptr;
        if (!image || image->width() != p.frameSize.width() ||
            image->height() != p.frameSize.height())
            return playing;
        m_surface.notifyContentWillChange(SkSurface::kRetain_ContentChangeMode);
        auto canvas = SkCanvas::MakeRasterDirect(m_surface.imageInfo(), m_pixels, surfaceWidth * 4);
        if (!canvas) return playing;
        auto &rect = p.rect;
        canvas->clipIRect(SkIRect::MakeXYWH(rect.x(), rect.y(), rect.width(), rect.height()));
        SkPaint copy;
        copy.setBlendMode(SkBlendMode::kSrc);
        canvas->drawImage(image, p.origin.x(), p.origin.y(), SkSamplingOptions(), &copy);
        if (p.overlaid)
            canvas->drawImage(
                SkImages::RasterFromPixmap(m_compositor.overlay().pixmap(), nullptr, nullptr), 0,
                0);
        user_pixel_rect damage{unsigned(rect.x()), unsigned(rect.y()), unsigned(rect.width()),
                               unsigned(rect.height())};
        if (presentView(m_pixels, {}, &damage, 1)) {
            // The next composite draws the frame again and presents it.
            p.valid = false;
            return playing;
        }
        for (int y = rect.y(); y < rect.maxY(); ++y)
            std::memcpy(m_presented + y * surfaceWidth + rect.x(),
                        m_pixels + y * surfaceWidth + rect.x(), rect.width() * 4);
        p.shown = WTF::move(frame);
        return playing;
    }

    SOS2::LayerCompositor &m_compositor;
    SkSurface &m_surface;
    uint32_t *const m_pixels;
    uint32_t *const m_presented;
    std::atomic<bool> m_enabled{false};
};

class NativeChromeClient final : public EmptyChromeClient {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(NativeChromeClient);
    FrameSchedule &schedule;
    Compositors &compositors;
    // Where the page was scrolled when an element went fullscreen.
    ScrollPosition beforeFullscreen;

    bool composited() const { return compositors.current->active(); }

public:
    NativeChromeClient(FrameSchedule &value, Compositors &layers)
        : schedule(value), compositors(layers) { }

    // While composited, layer invalidations reach the compositor instead.
    void invalidateRootView(const IntRect &rect) final {
        if (!composited()) schedule.presentation.unite(FrameSchedule::clip(rect));
    }

    void invalidateContentsAndRootView(const IntRect &rect) final {
        if (!composited()) schedule.invalidate(rect);
    }

    void invalidateContentsForSlowScroll(const IntRect &rect) final {
        if (!composited()) schedule.invalidate(rect);
    }

    void scroll(const IntSize &delta, const IntRect &rect, const IntRect &clip) final {
        if (composited()) schedule.hintScroll(delta, rect, clip);
        else schedule.scroll(delta, rect, clip);
    }

    // Keyboard focus reaches form controls and links.
    KeyboardUIMode keyboardUIMode() final {
        return static_cast<KeyboardUIMode>(KeyboardAccessFull | KeyboardAccessTabsToLinks);
    }

    bool scheduleRenderingUpdate() final {
        schedule.updatePending = true;
        return true;
    }

    void triggerRenderingUpdate() final { schedule.updatePending = true; }

    GraphicsLayerFactory *graphicsLayerFactory() const final {
        return &compositors.current->factory();
    }

    void attachRootGraphicsLayer(LocalFrame &, GraphicsLayer *layer) final {
        auto &compositor = *compositors.current;
        bool wasActive = compositor.active();
        compositor.setRoot(layer);
        // Leaving compositing repaints the whole view directly; entering it
        // drops direct-paint damage and its pending refinement, since the
        // compositor draws everything.
        if (wasActive && !layer) schedule.invalidate(IntRect(0, 0, pageWidth, pageHeight));
        if (!wasActive && layer) {
            schedule.damage = Region();
            schedule.refineAfter = 0;
        }
        schedule.updatePending = true;
    }

    // Composite for animated transforms and opacity, and on the CPU for video,
    // whose frames the compositor draws without repainting the page.
    // will-change and backdrop filters composite regardless; fixed and
    // overflow scrolling stay painted.
    CompositingTriggerFlags allowedCompositingTriggers() const final {
        CompositingTriggerFlags triggers = AnimationTrigger | AnimatedOpacityTrigger;
        if (!compositors.usesGPU()) triggers |= VideoTrigger;
        return triggers;
    }

    // Fullscreen is the page's view filled with the element (WebCore's
    // :fullscreen style), as WebKit's WebFullScreenManager enters it but
    // without a window of its own; the top bar stays. A video's
    // webkitEnterFullscreen() comes here too. Leaving, the page scrolls back
    // to where it was.
    bool supportsFullScreenForElement(const Element &, bool) final { return true; }

    void enterFullScreenForElement(Element &element,
                                   HTMLMediaElementEnums::VideoFullscreenMode mode,
                                   CompletionHandler<void(ExceptionOr<void>)> &&willEnter,
                                   CompletionHandler<bool(bool)> &&didEnter) final {
        Ref document = element.document();
        // Where the page was before the first element went fullscreen: a
        // nested one, or the one DocumentFullscreen enters again on its exit,
        // finds the page laid out for fullscreen.
        if (auto *main = document->mainFrameDocument();
            main && main->view() && !main->fullscreen().fullscreenElement())
            beforeFullscreen = main->view()->scrollPosition();
        auto result = document->fullscreen().willEnterFullscreen(element, mode);
        bool entered = !result.hasException();
        willEnter(WTF::move(result));
        if (entered) document->updateLayout();
        didEnter(entered);
    }

    void exitFullScreenForElement(Element *element, CompletionHandler<void()> &&done) final {
        if (!element) return done();
        Ref document = element->document();
        auto *main = document->mainFrameDocument();
        RefPtr view = main ? main->view() : nullptr;
        if (!document->fullscreen().willExitFullscreen()) return done();
        done();
        if (view) {
            view->forceLayout();
            view->setScrollPosition(beforeFullscreen);
        }
    }
};

namespace SOS2 {
// Every page's settings, the shared workers' pages' included (web_workers.cpp).
void applySettings(Settings &settings) {
    settings.setScriptEnabled(true);
    settings.setImagesEnabled(true);
    settings.setLoadsImagesAutomatically(true);
    // A form with invalid controls (an empty required field) does not submit;
    // the first takes the focus. WebCore's default, off, submitted it anyway.
    settings.setInteractiveFormValidationEnabled(true);
    // Layer compositing (web_compositor.h).
    settings.setAcceleratedCompositingEnabled(true);
    // WebGL 1 and 2, drawn on the CPU or on the phones' GPUs
    // (GraphicsContextGLSOS2 in the WebKit port).
    settings.setWebGLEnabled(true);
    // Pages never zoom, so the visual viewport is always the layout viewport.
    // With WebCore's visual-viewport mode on, each scroll step moves the layout
    // viewport and lays out and repaints every fixed-position element; without
    // it they are only moved. The viewport patch still reports the layout
    // viewport where the page is scrolled to, for intersection observers.
    settings.setVisualViewportEnabled(false);
    settings.setHiddenPageDOMTimerThrottlingEnabled(true);
    settings.setHiddenPageCSSAnimationSuspensionEnabled(true);
    settings.setLocalStorageEnabled(true);
    settings.setIndexedDBAPIEnabled(false);
    settings.setSessionStorageEnabled(true);
    settings.setCookieEnabled(true);
    settings.setAsyncClipboardAPIEnabled(false);
    settings.setJavaScriptCanAccessClipboard(false);
    // A frame from another origin than its page's gets storage of its own for
    // that page, kept in memory, as in WebKit (web_storage.cpp's transient
    // namespace).
    settings.setStorageBlockingPolicy(StorageBlockingPolicy::BlockThirdParty);
    // The web features WPE WebKit turns on (UnifiedWebPreferences.yaml's
    // WebKit defaults) and WebCore's own defaults leave off. Still off:
    // IndexedDB, service workers, the Cache API, the download attribute and
    // directory uploads, which need storage, downloads and file uploads SOS2
    // lacks (docs/architecture.md).
    settings.setLazyImageLoadingEnabled(true);
    settings.setLazyIframeLoadingEnabled(true);
    settings.setNavigationAPIEnabled(true);
    settings.setUserActivationAPIEnabled(true);
    settings.setVisualViewportAPIEnabled(true);
    settings.setCompressionStreamEnabled(true);
    settings.setDataTransferItemsEnabled(true);
    settings.setGenericCueAPIEnabled(true);
    settings.setScreenWakeLockAPIEnabled(true);
    // Permissions answer as WPE's do when its application does not:
    // "prompt" (web_platform.cpp).
    settings.setPermissionsAPIEnabled(true);
    // The media engine answers as MediaSource.isTypeSupported does
    // (MediaPlayerPrivateSOS2.cpp).
    settings.setMediaCapabilitiesEnabled(true);
    settings.setMediaCapabilitiesExtensionsEnabled(true);
    // Sent as keepalive loads, as WebKit's network process sends them
    // (web_platform.cpp).
    settings.setBeaconAPIEnabled(true);
    // In this process, each on a page of its own (web_workers.cpp).
    settings.setSharedWorkerEnabled(true);
    // In the page's view (NativeChromeClient).
    settings.setFullScreenEnabled(true);
    settings.setCrossOriginOpenerPolicyEnabled(true);
    settings.setCrossOriginEmbedderPolicyEnabled(true);
    settings.setClearSiteDataHTTPHeaderEnabled(true);
    settings.setCSSScrollbarColorEnabled(true);
    settings.setCSSFontVariantEmojiEnabled(true);
    settings.setCSSTextTransformMathAutoEnabled(true);
    settings.setCoreMathMLEnabled(true);
    settings.setTextAreasAreResizable(true);
    settings.setNeedsSiteSpecificQuirks(true);
    settings.setDefaultFontSize(18);
    settings.setDefaultFixedFontSize(16);
    settings.setStandardFontFamily("DejaVu Serif"_s);
    settings.setSerifFontFamily("DejaVu Serif"_s);
    settings.setSansSerifFontFamily("DejaVu Sans"_s);
    settings.setFixedFontFamily("DejaVu Sans Mono"_s);
    settings.setCursiveFontFamily("DejaVu Sans"_s);
    settings.setFantasyFontFamily("DejaVu Sans"_s);
}
} // namespace SOS2

int main() {
    // MADV_DONTNEED only zeroes SOS2 pages and frees nothing: never purge.
    mi_option_set(mi_option_purge_delay, -1);
    // SOS2 commits memory when it is mapped, so the 64-bit engine's address
    // space reservations, the JIT pool and the structure heap, are cut to what
    // pages use (ARM32 runs JavaScriptCore's interpreter: WebKit has no ARMv7
    // JIT). GC marking and the JIT worklist keep JavaScriptCore's defaults: a
    // marker per CPU the page can use and three compiler threads.
    // ScriptController's own JSC::initialize() below then does nothing.
    JSC::initialize([] {
#if CPU(ADDRESS64)
        JSC::Options::structureHeapSizeInKB() = 16 * 1024;
        JSC::Options::jitMemoryReservationSize() = 16 * MB;
#endif
        // The sos2.jsc= boot argument, such as useDFGJIT=false (LLInt and the
        // baseline JIT) or useJIT=false (LLInt alone); a bad one stops here.
        if (const char *options = sos2_engine_options())
            RELEASE_ASSERT(JSC::Options::setOptions(options));
    });
    ScriptController::initializeMainThread();
    ProcessCapabilities::setCanUseAcceleratedBuffers(false);
    SOS2::installPlatformStrategies();
    SOS2::installSharedWorkers();
    ProcessWarming::prewarmGlobally();
    FrameSchedule schedule;
    // Before the page: layers keep pointers to their compositor until destroyed.
    Compositors compositors;
    // An identifier gives the page a media session manager, without which
    // media elements never start playing.
    auto configuration = pageConfigurationWithEmptyClients(PageIdentifier::generate(),
                                                           PAL::SessionID::defaultSessionID());
    configuration.chromeClient = makeUniqueRef<NativeChromeClient>(schedule, compositors);
    SOS2::configureInput(configuration);
    SOS2::configureNavigation(configuration);
    SOS2::configureNetwork(configuration);
    SOS2::configureStorage(configuration);
    std::get<PageConfiguration::LocalMainFrameCreationParameters>(
        configuration.mainFrameCreationParameters)
        .effectiveSandboxFlags = {};
    // Pages see the view as their screen (PlatformScreenSOS2.cpp).
    setScreenWidthSOS2(pageWidth);
    auto page = Page::create(WTF::move(configuration));
    auto &settings = page->settings();
    SOS2::applySettings(settings);
    auto frame = page->localMainFrame();
    frame->setView(LocalFrameView::create(*frame, IntSize(pageWidth, pageHeight)));
    frame->init();
    // Keep WebKit's root scrolling enabled. Disabling scrollbars also disables
    // wheel scrolling and makes controls below the initial viewport unreachable.
    auto url = SOS2::initialBrowserURL();
    frame->loader().load(FrameLoadRequest(*frame, ResourceRequest(URL(url))));
    // The surface's pixels, and those the kernel was last given; of each, the
    // view's.
    std::vector<uint32_t> surfacePixels(surfaceWidth * pageHeight);
    std::vector<uint32_t> presentedSurface(surfaceWidth * pageHeight);
    uint32_t *const pixels = surfacePixels.data() + SOS2::barWidth;
    uint32_t *const presentedPixels = presentedSurface.data() + SOS2::barWidth;
    bool hasPresented = false;
    // The side bar. The first frame carries it; later it goes alone.
    SOS2::SideBar bar;
    auto barCanvas = SkCanvas::MakeRasterDirect(
        SkImageInfo::Make(SOS2::barWidth, pageHeight, kBGRA_8888_SkColorType, kPremul_SkAlphaType),
        surfacePixels.data(), surfaceWidth * 4);
    if (!barCanvas) return 3;
    // Every surface draws text as WebKit's own layer tiles do (contrast and
    // gamma from FontRenderOptions), so text keeps its weight across paths.
    auto surfaceProps = FontRenderOptions::singleton().createSurfaceProps();
    auto surface = SkSurfaces::WrapPixels(
        SkImageInfo::Make(pageWidth, pageHeight, kBGRA_8888_SkColorType, kPremul_SkAlphaType),
        pixels, surfaceWidth * 4, &surfaceProps);
    if (!surface) return 3;
    schedule.pixels = pixels;
    schedule.surface = surface.get();
    std::unique_ptr<SOS2::GPURaster> gpu;
    // Skia's GPU backend when the kernel offers a GPU (web_gpu.h), and with it
    // WebKit's compositor (web_gpu_compositor.h).
    gpu = SOS2::GPURaster::create(pageWidth, pageHeight, SOS2::barWidth);
    schedule.gpu = gpu.get();
    // No layer exists yet: the first compositing update uses this compositor.
    if (gpu && (compositors.gpu = SOS2::GPUCompositor::create(pageWidth, pageHeight))) {
        // Layer tiles and canvases may then be GPU buffers.
        ProcessCapabilities::setCanUseAcceleratedBuffers(true);
        // Fixed-position elements get layers of their own, which WebCore moves
        // as the page scrolls; painted into the page they are repainted at
        // their old and new place on every scroll step.
        settings.setAcceleratedCompositingForFixedPositionEnabled(true);
        compositors.current = compositors.gpu.get();
    }
    auto &presenter =
        *new VideoPresenter(compositors.cpu, *surface, pixels, presentedPixels);

    // Returning from here destroys what the presenter draws into, and in
    // this order: first keep it from drawing again.
    struct PresenterStop {
        ~PresenterStop() { SOS2::surfaceLock().lock(); }
    } presenterStop;

    bool blendFallback = false;
    bool handBackAnimations = false;
    // Lost for good: repaint and present everything on the CPU.
    auto loseGPU = [&] {
        gpu.reset();
        schedule.gpu = nullptr;
        hasPresented = false;
        surface->notifyContentWillChange(SkSurface::kRetain_ContentChangeMode);
        schedule.invalidate(IntRect(0, 0, pageWidth, pageHeight));
        if (compositors.usesGPU()) {
            // WebKit's layers need the GPU: composite no more. The next update
            // drops them, and WebCore paints the whole view directly from then on.
            compositors.gpu->lose();
            ProcessCapabilities::setCanUseAcceleratedBuffers(false);
            settings.setAcceleratedCompositingEnabled(false);
            handBackAnimations = true;
        }
        compositors.current->redrawAll();
        schedule.updatePending = true;
    };
    SOS2::Input input(page.get());
    bool painted = false;
    bool wasVisible = false;
    uint64_t nextFrame = 0;
    for (;;) {
        // Drive WebKit's actual event loop: timers, promise jobs and DOM events.
        RunLoop::cycle();
        SOS2::handleBrowserCommands(page.get());
        SOS2::saveStorage();
        relieveMemory();
        // Bound work per frame even when a device or page produces continuous input.
        for (unsigned budget = 0; budget < 64; ++budget) {
            user_input_event event;
            int received = sos2_next_event(&event);
            if (received < 0) return 5;
            if (!received) break;
            if (bar.route(event, page.get())) input.handle(event);
        }
        auto surfaceState = sos2_surface_state();
        bool visible = surfaceState & USER_SURFACE_VISIBLE;
        if (page->isVisible() != visible) page->setIsVisible(visible);
        // The display's GPU failed: an idle page presenting GPU frames would
        // present nothing more and stay blank, so lose the GPU now, as a
        // failed present would. Frames read back (the Nexus 5's) need none.
        if (schedule.gpuPresents() && !(surfaceState & USER_SURFACE_GPU_FRAMES)) loseGPU();
        presenter.setEnabled(visible && !gpu);
        // The shell and compositor retain the last presented page. Hidden-page
        // invalidations remain in schedule.damage; visibility alone only needs
        // a rendering update, not a full raster/upload of unchanged content.
        if (visible && !wasVisible) schedule.updatePending = true;
        wasVisible = visible;
        auto now = microseconds();
        if (visible && schedule.refineAfter && now >= schedule.refineAfter) {
            // Skia's clipped curve coverage can differ by a few edge pixels
            // from an unclipped paint. Keep movement cheap, then refine once
            // after 150 ms without further scrolling. Start this interval after
            // the last paint, so a slow frame cannot trigger it mid-gesture.
            schedule.invalidate(IntRect(0, 0, pageWidth, pageHeight));
            schedule.refineAfter = 0;
        }
        auto *compositor = compositors.current;
        if (compositor->active() && compositor->refinementDue(now)) schedule.updatePending = true;
        bool compositeDue = compositor->active() && compositor->needsComposite();
        if (now >= nextFrame &&
            (schedule.updatePending ||
             ((schedule.hasDamage() || compositeDue) && (visible || !painted)))) {
            // Schedule against frame start; work no longer adds a fixed sleep
            // to every frame. WebKit applies hidden-page animation/timer policy.
            nextFrame = now + 16667;
            // Frames that only run the compositor's own animations skip WebCore.
            bool update = schedule.updatePending || schedule.hasDamage() || !compositor->active() ||
                          !compositor->compositesWithoutUpdate();
            schedule.updatePending = false;
            if (update) {
                page->isolatedUpdateRendering();
                // Scripts and the update may have left WebGL's context
                // current; the layer flush paints tiles with Skia's.
                if (gpu) gpu->makeCurrent();
                // Let WebCore take over both painting and animation when a
                // blend needs its backdrop, keeping GPU raster and presentation.
                if (gpu && compositors.usesGPU()) {
                    bool flatten = needsBlendFallback(page.get());
                    if (flatten != blendFallback) {
                        blendFallback = flatten;
                        setLayerCompositing(page.get(), !flatten);
                        handBackAnimations |= flatten;
                        schedule.invalidate(IntRect(0, 0, pageWidth, pageHeight));
                        schedule.updatePending = true;
                        continue;
                    }
                }
                if (std::exchange(handBackAnimations, false)) {
                    handBackAcceleratedAnimations(page.get());
                    schedule.updatePending = true;
                }
                // Layer backings repaint inside WebCore's layer flush.
                if (compositor->active()) {
                    frame->view()->flushCompositingStateIncludingSubframes();
                    compositor->commit();
                }
            }
            bool composited = compositor->active();
            if ((composited ? compositor->needsComposite() || schedule.presentScroll.rect.width
                            : schedule.hasDamage()) &&
                (visible || !painted)) {
                // The video presenter draws into the surface and presents too.
                std::lock_guard surfaceGuard(SOS2::surfaceLock());
                // Retain the rest of the backing store. Invalidations raised by
                // paint itself remain queued for the following frame.
                auto damage = std::exchange(schedule.damage, Region());
                auto presentation = std::exchange(schedule.presentation, IntRect());
                presentation.unite(damage.bounds());
                auto rectangles = damage.rects();
                // Dense damage paints as one rectangle, sparse damage (e.g. two
                // small animations far apart) rectangle by rectangle: each paint
                // walks the render tree (SOS2::coalesceDamage). The strips a fast
                // scroll exposed paint apart even when dense; the idle refinement
                // reconciles Skia's clip-dependent coverage of curved edges.
                if (!composited && !rectangles.isEmpty() &&
                    SOS2::coalesceDamage(rectangles.size(), damage.totalArea(),
                                         damage.bounds().size().unclampedArea(),
                                         !schedule.copiedSincePaint)) {
                    damage = Region(damage.bounds());
                    rectangles.clear();
                    rectangles.append(damage.bounds());
                }
                // On the GPU when the kernel offers one, else into the pixel buffer.
                if (gpu) gpu->makeCurrent();
                auto *canvas = (gpu ? &gpu->surface() : surface.get())->getCanvas();
                // The main frame fills every rect it paints with its opaque base
                // background first. Clear only where it returns without painting
                // (no render tree yet, layout pending), so old pixels never stay.
                auto &view = *frame->view();
                bool paintsBackground = frame->contentRenderer() &&
                                        view.layoutContext().inPaintableState() &&
                                        !view.needsLayout();
                schedule.painting = true;
                // Only the compositor's damage changed: it draws it, or leaves
                // it to be painted flattened below.
                bool flatten = false;
                if (composited) {
                    auto composition = compositor->composite(*canvas);
                    flatten = composition.flatten;
                    rectangles = composition.damage.rects();
                    presentation = composition.damage.bounds();
                }
                if (!composited || flatten) {
                    // A composited tree the compositor cannot draw paints flattened.
                    auto behavior = view.paintBehavior();
                    if (composited)
                        view.setPaintBehavior(behavior | PaintBehavior::FlattenCompositingLayers);
                    for (const auto &rect : rectangles) {
                        canvas->save();
                        canvas->clipRect(
                            SkRect::MakeXYWH(rect.x(), rect.y(), rect.width(), rect.height()));
                        if (!paintsBackground) canvas->clear(SK_ColorWHITE);
                        {
                            GraphicsContextSkia context(*canvas, RenderingMode::Unaccelerated,
                                                        RenderingPurpose::Snapshot);
                            view.paint(context, rect);
                            if (composited) paintLayeredScrollbars(view, context, rect);
                        }
                        canvas->restore();
                    }
                    if (composited) view.setPaintBehavior(behavior);
                }
                // A scroll hint shifts every presented pixel in its rectangle,
                // so then the whole viewport is compared.
                if (composited && schedule.presentScroll.rect.width) {
                    presentation = IntRect(0, 0, pageWidth, pageHeight);
                    rectangles.clear();
                    rectangles.append(presentation);
                }
                schedule.painting = false;
                if (!composited) {
                    if (damage.totalArea() == uint64_t(pageWidth) * pageHeight)
                        schedule.refineAfter = 0;
                    else if (schedule.copiedSincePaint)
                        schedule.refineAfter = microseconds() + 150000;
                    schedule.copiedSincePaint = false;
                }
                // GPU frames go to the compositor from the surface itself;
                // otherwise GPU painting is read back into the pixel buffer.
                bool gpuFrame = schedule.gpuPresents();
                IntRect shown = hasPresented ? presentation : IntRect(0, 0, pageWidth, pageHeight);
                // The first frame is the whole surface, the side bar with it.
                bool first = !hasPresented;
                if (first) bar.draw(gpuFrame ? gpu->frameCanvas() : *barCanvas, pageHeight);
                if (gpu &&
                    !(gpuFrame ? gpu->present(shown, first)
                               : gpu->readBack(rectangles.span(), pixels, surfaceWidth))) {
                    loseGPU();
                    continue;
                }
                if (gpuFrame) {
                    hasPresented = true;
                    schedule.presentScroll = {};
                    schedule.multipleScrolls = false;
                } else {
                    auto scroll = std::exchange(schedule.presentScroll, user_pixel_scroll{});
                    if (std::exchange(schedule.multipleScrolls, false) || !hasPresented)
                        scroll = {};
                    // The kernel takes only a scroll that keeps some of its
                    // rectangle, and a refused frame ends the page: a jump of a
                    // screen or more, as YouTube's to the top when a video opens
                    // from far down its results, goes as patches instead.
                    if (scroll.rect.width &&
                        !SOS2::scrollPixels(
                             presentedPixels, surfaceWidth, pageWidth, pageHeight,
                             {scroll.rect.x, scroll.rect.y, scroll.rect.width, scroll.rect.height},
                             scroll.dx, scroll.dy)
                             .width)
                        scroll = {};
                    SOS2::PixelDamage bounds{static_cast<unsigned>(presentation.x()),
                                             static_cast<unsigned>(presentation.y()),
                                             static_cast<unsigned>(presentation.width()),
                                             static_cast<unsigned>(presentation.height())};
                    SOS2::PixelDamageList patches;
                    if (!hasPresented) patches = {{{0, 0, pageWidth, pageHeight}}, 1};
                    else if (scroll.rect.width || composited) {
                        // Both retained images received the same scroll above.
                        // Only clipped paint can change their remaining pixels:
                        // compare exposed strips and fixed content, not the whole
                        // viewport on every touch movement. Multiple scrolls use
                        // the full presentation comparison through the fallback.
                        // A composited frame changed only the compositor's
                        // damage: compare each of its rectangles, not the span
                        // between them.
                        for (const auto &rect : rectangles)
                            SOS2::appendChangedRegions(
                                patches, pixels, presentedPixels, surfaceWidth,
                                {unsigned(rect.x()), unsigned(rect.y()), unsigned(rect.width()),
                                 unsigned(rect.height())});
                    } else
                        patches =
                            SOS2::changedRegions(pixels, presentedPixels, surfaceWidth, bounds);
                    static_assert(SOS2::PixelDamageList::limit == USER_FRAME_RECTS);
                    if (patches.count || scroll.rect.width) {
                        user_pixel_rect damageRects[USER_FRAME_RECTS];
                        for (unsigned i = 0; i < patches.count; ++i) {
                            auto r = patches.rects[i];
                            damageRects[i] = {r.x, r.y, r.width, r.height};
                        }
                        user_pixel_rect whole{0, 0, surfaceWidth, pageHeight};
                        if (first ? sos2_present_frame(surfacePixels.data(), &scroll, &whole, 1)
                                  : presentView(pixels, scroll, damageRects, patches.count))
                            return 4;
                        for (unsigned i = 0; i < patches.count; ++i) {
                            auto r = patches.rects[i];
                            for (unsigned y = r.y; y < r.y + r.height; ++y)
                                std::memcpy(presentedPixels + y * surfaceWidth + r.x,
                                            pixels + y * surfaceWidth + r.x, r.width * 4);
                        }
                        hasPresented = true;
                    }
                }
            }
        }
        // Back gained or lost an address to go to: the bar alone is drawn
        // again and presented.
        if (hasPresented && bar.stale()) {
            std::lock_guard surfaceGuard(SOS2::surfaceLock());
            bool gpuFrame = schedule.gpuPresents();
            if (gpuFrame) gpu->makeCurrent();
            bar.draw(gpuFrame ? gpu->frameCanvas() : *barCanvas, pageHeight);
            user_pixel_rect columns{0, 0, SOS2::barWidth, pageHeight};
            user_pixel_scroll none{};
            if (gpuFrame) {
                if (!gpu->present({}, true)) {
                    loseGPU();
                    continue;
                }
            } else if (sos2_present_frame(surfacePixels.data(), &none, &columns, 1)) return 4;
        }
        SOS2::publishBrowserState(page.get());
        if (!painted && !frame->loader().isLoading() &&
            !frame->loader().provisionalDocumentLoader() &&
            frame->document()->readyState() == Document::ReadyState::Complete)
            painted = true;
        // Keep timers, input and incremental network I/O responsive without
        // running layout, rasterization or framebuffer copies on an idle page.
        now = microseconds();
        uint64_t delayUs = 8000;
        // A composite is due for the compositor's own animations as well.
        compositeDue = compositors.current->active() && compositors.current->needsComposite();
        if (schedule.updatePending ||
            ((schedule.hasDamage() || compositeDue) && (visible || !painted)))
            delayUs = nextFrame > now ? std::min<uint64_t>(4000, nextFrame - now) : 1;
        struct timespec delay = {0, static_cast<long>(delayUs * 1000)};
        nanosleep(&delay, nullptr);
    }
}
