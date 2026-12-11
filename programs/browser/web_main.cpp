#include "config.h"
#include <WebCore/BackForwardCache.h>
#include <WebCore/CaptionUserPreferences.h>
#include <WebCore/ColorChooser.h>
#include <WebCore/DataListSuggestionPicker.h>
#include <WebCore/Document.h>
#include <WebCore/DocumentFullscreen.h>
#include <WebCore/DocumentView.h>
#include <WebCore/EmptyClients.h>
#include <WebCore/FallbackPopupMenu.h>
#include <WebCore/FontRenderOptions.h>
#include <WebCore/FrameLoader.h>
#include <WebCore/FrameLoadRequest.h>
#include <WebCore/GraphicsContextSkia.h>
#include <WebCore/HTMLSelectElement.h>
#include <WebCore/LocalFrame.h>
#include <WebCore/LocalFrameInlines.h>
#include <WebCore/LocalFrameView.h>
#include <WebCore/MemoryRelease.h>
#include <WebCore/NavigationAction.h>
#include <WebCore/NodeDocument.h>
#include <WebCore/PaintPhase.h>
#include <WebCore/Page.h>
#include <WebCore/PageConfiguration.h>
#include <WebCore/PageGroup.h>
#include <WebCore/ProcessWarming.h>
#include <WebCore/ProcessCapabilities.h>
#include <WebCore/ScriptController.h>
#include <WebCore/Settings.h>
#include <WebCore/Region.h>
#include <WebCore/PlatformScreenSOS2.h>
#include <WebCore/RenderView.h>
#include <WebCore/Scrollbar.h>
#include <WebCore/WebCodecsSOS2.h>
#include <WebCore/GamepadProviderSOS2.h>
#include <pal/SessionID.h>
#include <JavaScriptCore/InitializeThreading.h>
#include <JavaScriptCore/Options.h>
#include <wtf/MainThread.h>
#include <wtf/RunLoop.h>
#include <wtf/text/WTFString.h>
#include <skia/core/SkSurface.h>
#include <skia/core/SkCanvas.h>
#include <skia/core/SkImage.h>
#include <sos2.h>
#include <sos2/system.h>
#include <bmalloc/mimalloc.h>
#include <time.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <thread>
#include <vector>
#include "MediaRendererSOS2.h"
#include "web_input.h"
#include "web_network.h"
#include "web_storage.h"
#include "web_browser.h"
#include "web_workers.h"
#include "web_serviceworkers.h"
#include "web_clock.h"
#include "web_damage.h"
#include "web_scrolling.h"
#include "web_compositor.h"
#include "http_client.h"
#include "web_bar.h"
#include "web_picker.h"
#include "web_notifications.h"

namespace SOS2 {
void installPlatformStrategies();
void configureNavigation(WebCore::PageConfiguration &);
}

using namespace WebCore;
using namespace WTF;
using SOS2::microseconds;
// The page's surface: as wide as the screen (sos2_surface_width), USER_SURFACE_HEIGHT
// tall. The side bar (web_bar.h) has its left columns and the page's view the
// rest, pageWidth of them: the view's pixels lie in the surface's rows, which
// are surfaceWidth apart, so everything below works in the view's own
// coordinates and only presenting adds the bar's width.
static const unsigned surfaceWidth = sos2_surface_width(), pageWidth = SOS2::viewWidth(),
                      pageHeight = USER_SURFACE_HEIGHT;

// Presents rectangles of the view from its pixels, as sos2_surface_present does
// the surface's.
static int presentView(const uint32_t *pixels, user_surface_scroll scroll, user_surface_rect *rects,
                       unsigned count) {
    if (scroll.rect.width) scroll.rect.x += SOS2::barWidth;
    for (unsigned i = 0; i < count; ++i) rects[i].x += SOS2::barWidth;
    return sos2_surface_present(pixels - SOS2::barWidth, &scroll, rects, count);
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
    user_surface_scroll presentScroll{};
    bool multipleScrolls = false;
    SkSurface *surface = nullptr;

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
        surface->notifyContentWillChange(SkSurface::kRetain_ContentChangeMode);
        auto copied = SOS2::scrollPixels(pixels, surfaceWidth, pageWidth, pageHeight, area,
                                         delta.width(), delta.height());
        if (!copied.width) {
            invalidate(rect);
            return;
        }
        // A frame may retain one scroll. Multiple callbacks fall back to exact
        // patches against the unmodified presentation reference, preserving
        // ordering even for overlapping or nested scroll rectangles.
        if (presentScroll.rect.width) multipleScrolls = true;
        else
            presentScroll = {
                {area.x, area.y, area.width, area.height}, delta.width(), delta.height()};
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
// presents that rectangle. Never destroyed: its thread may run as the
// process ends.
class VideoPresenter {
public:
    VideoPresenter(SOS2::LayerCompositor &compositor, SkSurface &surface, uint32_t *pixels,
                   uint32_t *presented)
        : m_compositor(compositor), m_surface(surface), m_pixels(pixels), m_presented(presented) {
        std::thread([this] { run(); }).detach();
    }

    // While the page shows, and nothing covers it.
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
                // Disabled while it waited: whatever covers the view now
                // (web_picker.h) took the lock after disabling it.
                valid =
                    m_enabled.load(std::memory_order_relaxed) && m_compositor.presentation().valid;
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
        user_surface_rect damage{unsigned(rect.x()), unsigned(rect.y()), unsigned(rect.width()),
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

// The wait for a script's dialog, which main sets (NativeChromeClient).
static Function<void()> waitForDialog;

class NativeChromeClient final : public EmptyChromeClient {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(NativeChromeClient);
    FrameSchedule &schedule;
    SOS2::LayerCompositor &compositor;
    // Where the page was scrolled when an element went fullscreen.
    ScrollPosition beforeFullscreen;

    bool composited() const { return compositor.active(); }

public:
    NativeChromeClient(FrameSchedule &value, SOS2::LayerCompositor &layers)
        : schedule(value), compositor(layers) { }

    // The page is a browser's own, not a utility page as WebCore takes one
    // with an empty client for (an SVG image's), whose SVG animations never
    // start.
    bool isEmptyChromeClient() const final { return false; }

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

    GraphicsLayerFactory *graphicsLayerFactory() const final { return &compositor.factory(); }

    RefPtr<ColorChooser> createColorChooser(ColorChooserClient &client, const Color &color) final {
        return SOS2::createColorPicker(client, color);
    }

    // A script's window (window.open, after WebCore's popup blocker): its
    // address in a new page of the desktop's. The page has no window to
    // hand back, so the script gets null, as for a window opened with
    // noopener.
    RefPtr<Page> createWindow(LocalFrame &, const String &, const WindowFeatures &,
                              const NavigationAction &action) final {
        SOS2::browserOpen(action.url());
        return nullptr;
    }

    // A select element's menu (HTMLSelectElement::showPopup, the one caller):
    // WebKit's own, in the page, which WPE shows when its embedder has none.
    RefPtr<PopupMenu> createPopupMenu(PopupMenuClient &client) const final {
        return FallbackPopupMenu::create(static_cast<HTMLSelectElement &>(client));
    }

    RefPtr<DataListSuggestionPicker>
    createDataListSuggestionPicker(DataListSuggestionsClient &client) final {
        return SOS2::createSuggestionPicker(client);
    }

    bool canShowDataListSuggestionLabels() const final { return true; }

    // A script's alert, confirm and prompt, and the question before a page
    // with unsaved changes goes (web_picker.h): the script waits for the
    // answer, as in other browsers.
    static SOS2::DialogResult runDialog(SOS2::DialogKind kind, const String &message,
                                        const String &defaultText = {}) {
        SOS2::openDialog(kind, message, defaultText);
        if (waitForDialog) waitForDialog();
        return SOS2::dialogResult();
    }

    void runJavaScriptAlert(LocalFrame &, const String &message) final {
        runDialog(SOS2::DialogKind::Alert, message);
    }

    bool runJavaScriptConfirm(LocalFrame &, const String &message) final {
        return runDialog(SOS2::DialogKind::Confirm, message).accepted;
    }

    bool runJavaScriptPrompt(LocalFrame &, const String &message, const String &defaultValue,
                             String &result) final {
        auto answer = runDialog(SOS2::DialogKind::Prompt, message, defaultValue);
        result = answer.text;
        return answer.accepted;
    }

    bool canRunBeforeUnloadConfirmPanel() final { return true; }

    bool runBeforeUnloadConfirmPanel(String &&message, LocalFrame &) final {
        return runDialog(SOS2::DialogKind::BeforeUnload, message).accepted;
    }

    // A file control's chooser (web_picker.h), which answers the control
    // when it closes; the page goes on meanwhile.
    void runOpenPanel(LocalFrame &, FileChooser &chooser) final { SOS2::openFileChooser(chooser); }

    void attachRootGraphicsLayer(LocalFrame &, GraphicsLayer *layer) final {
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

    // Composite for animated transforms and opacity, and for video, whose
    // frames the compositor draws without repainting the page. will-change
    // and backdrop filters composite regardless; fixed and overflow
    // scrolling stay painted.
    CompositingTriggerFlags allowedCompositingTriggers() const final {
        return AnimationTrigger | AnimatedOpacityTrigger | VideoTrigger;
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
    settings.setSessionStorageEnabled(true);
    settings.setCookieEnabled(true);
    // navigator.clipboard writes the system's clipboard in a tap, as
    // execCommand("copy") does (the port's PasteboardSOS2.cpp); its reads
    // ask for paste access, which the editor client refuses, as when
    // Safari's paste prompt is dismissed.
    settings.setAsyncClipboardAPIEnabled(true);
    settings.setJavaScriptCanAccessClipboard(false);
    // A frame from another origin than its page's gets storage of its own for
    // that page, kept in memory, as in WebKit (web_storage.cpp's transient
    // namespace).
    settings.setStorageBlockingPolicy(StorageBlockingPolicy::BlockThirdParty);
    // The web features WPE WebKit or Safari turn on (UnifiedWebPreferences.yaml's
    // WebKit defaults) and WebCore's own defaults leave off.
    settings.setShouldRespectImageOrientation(true);
    settings.setAltitudeAngleEnabled(true);
    settings.setAzimuthAngleEnabled(true);
    settings.setEnableElementCurrentCSSZoom(true);
    settings.setCanvasColorSpaceEnabled(true);
    settings.setCSSDPropertyEnabled(true);
    settings.setMoveBeforeEnabled(true);
    settings.setOffscreenCanvasEnabled(true);
    settings.setOffscreenCanvasInWorkersEnabled(true);
    // Through SYS_AUDIO, decoding with FFmpeg (platform/audio/sos2 in the
    // WebKit port).
    settings.setWebAudioEnabled(true);
    // WebCodecs' audio decoders are on by default; its video ones decode
    // H.264, VP8 and VP9 with FFmpeg (platform/graphics/sos2).
    settings.setWebCodecsVideoEnabled(true);
    // video.requestVideoFrameCallback(), called for every frame shown, of a
    // MediaSource's video or a file's.
    settings.setRequestVideoFrameCallbackEnabled(true);
    // <input type=checkbox switch>, as in Safari: a switch the port paints in
    // the Adwaita theme (platform/graphics/adwaita/SwitchAdwaita.cpp).
    settings.setSwitchControlEnabled(true);
    // Suggestions under a text field (the browser's panel, web_picker.h) and
    // a colour control's first swatches, as in GTK's and Apple's WebKit.
    settings.setDataListElementEnabled(true);
    settings.setLazyImageLoadingEnabled(true);
    settings.setLazyIframeLoadingEnabled(true);
    settings.setNavigationAPIEnabled(true);
    // screen.orientation, always landscape (web_input.cpp); WebKit leaves its
    // locking off, as here.
    settings.setScreenOrientationAPIEnabled(true);
    // USB gamepads (GamepadProviderSOS2), seen while the page is on screen.
    // Each has a vibrationActuator, as in WPE WebKit, that lists no effects:
    // SOS2 drives no pad's motors.
    settings.setGamepadsEnabled(true);
    settings.setGamepadVibrationActuatorEnabled(true);
    // The Cache API, navigator.storage and the origin private file system
    // (web_cachestorage.cpp, web_filesystem.cpp).
    settings.setCacheAPIEnabled(true);
    settings.setStorageAPIEnabled(true);
    settings.setStorageAPIEstimateEnabled(true);
    // Clear-Site-Data: the network code clears what a response names
    // (web_network.cpp), WebCore its prefetches and back-forward pages.
    settings.setClearSiteDataHTTPHeaderEnabled(true);
    settings.setFileSystemEnabled(true);
    settings.setAccessHandleEnabled(true);
    settings.setFileSystemWritableStreamEnabled(true);
    // Handles cloned through postMessage() and kept in IndexedDB.
    settings.setFileSystemHandleSerializationEnabled(true);
    settings.setUserActivationAPIEnabled(true);
    settings.setVisualViewportAPIEnabled(true);
    settings.setCompressionStreamEnabled(true);
    settings.setDataTransferItemsEnabled(true);
    settings.setGenericCueAPIEnabled(true);
    settings.setScreenWakeLockAPIEnabled(true);
    // Notifications' as the person answered (web_notifications.h), the
    // others "prompt", as WPE's do when its application does not answer.
    settings.setPermissionsAPIEnabled(true);
    // A link's download attribute saves its target (web_downloads.h).
    settings.setDownloadAttributeEnabled(true);
    // A file control with webkitdirectory takes a folder's files, its
    // folders' included (web_picker.h).
    settings.setDirectoryUploadEnabled(true);
    // The media engine answers as MediaSource.isTypeSupported does
    // (MediaPlayerPrivateSOS2.cpp).
    settings.setMediaCapabilitiesEnabled(true);
    settings.setMediaCapabilitiesExtensionsEnabled(true);
    // Sent as keepalive loads, as WebKit's network process sends them
    // (web_platform.cpp).
    settings.setBeaconAPIEnabled(true);
    // In this process, each on a page of its own (web_workers.cpp).
    settings.setSharedWorkerEnabled(true);
    // In this process, each on a page of its own; the registrations are files
    // that every page process reads (web_serviceworkers.cpp).
    settings.setServiceWorkersEnabled(true);
    // Static routes (InstallEvent.addRoutes), as on Apple's systems; WebCore
    // turns navigation preload on itself.
    settings.setServiceWorkerInstallEventEnabled(true);
    // In the page's view (NativeChromeClient).
    settings.setFullScreenEnabled(true);
    settings.setCrossOriginOpenerPolicyEnabled(true);
    settings.setCrossOriginEmbedderPolicyEnabled(true);
    settings.setClearSiteDataHTTPHeaderEnabled(true);
    settings.setCSSScrollbarColorEnabled(true);
    settings.setCSSFontVariantEmojiEnabled(true);
    settings.setCSSTextTransformMathAutoEnabled(true);
    settings.setCoreMathMLEnabled(true);
    // Scoped custom element registries (new CustomElementRegistry(), given to
    // attachShadow() or createElement()): shipped in Safari, though WebKit
    // turns them on for Apple's ports alone.
    settings.setScopedCustomElementRegistryEnabled(true);
    // Observables (new Observable(), subscribe(), its operators and
    // EventTarget.when()): WebKit's implementation is marked testable and off
    // by default.
    settings.setObservableEnabled(true);
    // Features WebKit has written and keeps off by default (UnifiedWebPreferences.yaml
    // marks them developer, testable or preview): reflection of the ARIA
    // attributes that take keywords (ariaChecked and the like, limited to
    // their keywords), color-layers(), ident(), random-item(), the canvas's
    // beginLayer(), a shadow root's referenceTarget, @font-face's metric
    // overrides, overflow-clip-margin and popover="hint".
    settings.setEnumeratedARIAAttributeReflectionEnabled(true);
    settings.setCSSColorLayersEnabled(true);
    settings.setCSSIdentFunctionEnabled(true);
    settings.setCSSRandomItemFunctionEnabled(true);
    settings.setCanvasLayersEnabled(true);
    settings.setShadowRootReferenceTargetEnabled(true);
    settings.setCSSFontFaceMetricOverrideDescriptorsEnabled(true);
    settings.setCSSOverflowClipMarginEnabled(true);
    settings.setPopoverHintEnabled(true);
#if ENABLE(WEBASSEMBLY)
    // import source from a .wasm file.
    settings.setWebAssemblyESMIntegrationEnabled(true);
#endif
    // The date, time and colour controls Safari on an iPhone has. A date or
    // time control is a row of fields, as on a Mac: digits from the keyboard
    // (web_input.cpp) fill the field in focus, and '/', '-', ':' or an arrow
    // moves to the next. A colour is chosen on the browser's own panel
    // (web_picker.h).
    settings.setDateTimeInputsEditableComponentsEnabled(true);
    settings.setInputTypeDateEnabled(true);
    settings.setInputTypeTimeEnabled(true);
    settings.setInputTypeDateTimeLocalEnabled(true);
    settings.setInputTypeMonthEnabled(true);
    settings.setInputTypeWeekEnabled(true);
    settings.setInputTypeColorEnabled(true);
    settings.setInputTypeColorEnhancementsEnabled(true);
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
        // WebAssembly checks each memory access: SOS2 sends no fault to a
        // signal handler, which unchecked "fast" memories rely on.
        JSC::Options::useWasmFaultSignalHandler() = false;
#endif
        // JavaScriptCore features WebKit keeps behind testable settings:
        // import defer, and WebAssembly's JS types (WebAssembly.Function,
        // the type() of a memory, table or global).
        JSC::Options::useImportDefer() = true;
        JSC::Options::useWasmJSTypes() = true;
        // The sos2.jsc= boot argument, such as useDFGJIT=false (LLInt and the
        // baseline JIT) or useJIT=false (LLInt alone); a bad one stops here.
        if (auto options = sos2_start()->options)
            RELEASE_ASSERT(JSC::Options::setOptions(reinterpret_cast<const char *>(options)));
    });
    ScriptController::initializeMainThread();
    ProcessCapabilities::setCanUseAcceleratedBuffers(false);
    SOS2::installPlatformStrategies();
    SOS2::installSharedWorkers();
    SOS2::installServiceWorkers();
    installWebCodecsSOS2();
    installGamepadProviderSOS2();
    ProcessWarming::prewarmGlobally();
    // Back and Forward show a page left as it was, its scripts' state and
    // all, when WebCore's rules let it be kept (no unload handler, no media
    // playing, nothing still loading): one page, where WebKit keeps two with
    // half a gigabyte of memory; releaseMemory drops it.
    BackForwardCache::singleton().setMaxSize(1);
    FrameSchedule schedule;
    // Before the page: layers keep pointers to their compositor until destroyed.
    SOS2::LayerCompositor compositor(pageWidth, pageHeight);
    // An identifier gives the page a media session manager, without which
    // media elements never start playing.
    auto configuration = pageConfigurationWithEmptyClients(PageIdentifier::generate(),
                                                           PAL::SessionID::defaultSessionID());
    configuration.chromeClient = makeUniqueRef<NativeChromeClient>(schedule, compositor);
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
    // WebCore takes a page's notifications as given (Document::notificationClient).
    SOS2::provideNotifications(page.get());
    auto &settings = page->settings();
    SOS2::applySettings(settings);
    // A media element shows its <track default> of subtitles or captions, and
    // so loads it, as the HTML standard's automatic selection has it and other
    // browsers do; it also shows subtitles in the reader's language under
    // sound in another. WebCore's own preferences show forced subtitles alone
    // (only Apple's builds read a system setting).
    page->group().ensureCaptionPreferences().setCaptionDisplayMode(
        CaptionUserPreferences::CaptionDisplayMode::Automatic);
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
    // The colour panel (web_picker.h) covers the view while it is open, drawn
    // over the pixels last presented: the page's own stay as they were, and
    // its frames run without painting, their damage kept, until it closes.
    auto panelCanvas = SkCanvas::MakeRasterDirect(
        SkImageInfo::Make(pageWidth, pageHeight, kBGRA_8888_SkColorType, kPremul_SkAlphaType),
        presentedPixels, surfaceWidth * 4);
    if (!panelCanvas) return 3;
    // Every surface draws text as WebKit's own layer tiles do (contrast and
    // gamma from FontRenderOptions), so text keeps its weight across paths.
    auto surfaceProps = FontRenderOptions::singleton().createSurfaceProps();
    auto surface = SkSurfaces::WrapPixels(
        SkImageInfo::Make(pageWidth, pageHeight, kBGRA_8888_SkColorType, kPremul_SkAlphaType),
        pixels, surfaceWidth * 4, &surfaceProps);
    if (!surface) return 3;
    schedule.pixels = pixels;
    schedule.surface = surface.get();
    auto &presenter = *new VideoPresenter(compositor, *surface, pixels, presentedPixels);

    // Returning from here destroys what the presenter draws into, and in
    // this order: first keep it from drawing again.
    struct PresenterStop {
        ~PresenterStop() { SOS2::surfaceLock().lock(); }
    } presenterStop;

    SOS2::Input input(page.get());
    // Whether a panel (web_picker.h) covers the view, and the rows it was
    // drawn on: those in view, fewer while the touch keyboard is up (the
    // view's own height, web_input.cpp).
    bool covered = false;
    int coveredHeight = 0;
    auto panelHeight = [&] {
        auto *view = frame->view();
        return view ? std::min(view->height(), int(pageHeight)) : int(pageHeight);
    };
    bool painted = false;
    bool wasVisible = false;
    // What the surface events say: whether the surface is on screen. A new
    // process finds one waiting.
    bool visible = false;
    // Whether a frame has work: a rendering update, or damage or the
    // compositor's own animations to show where nothing covers them.
    auto frameWanted = [&] {
        return schedule.updatePending ||
               (!covered &&
                (schedule.hasDamage() || (compositor.active() && compositor.needsComposite())) &&
                (visible || !painted));
    };
    // A script's dialog holds its script until the panel closes, and nothing
    // else of the page runs meanwhile, as in WebKit, whose web process waits
    // for its UI process's answer: no timers, loads or frames, and no input
    // but the panel's and the rows in view. The side bar's buttons do
    // nothing; focus changes and the desktop's commands wait for the script.
    waitForDialog = [&] {
        presenter.setEnabled(false);
        bool shown = false;
        while (SOS2::dialogOpen()) {
            if (visible && (!shown || SOS2::Panel::stale() || coveredHeight != panelHeight())) {
                std::lock_guard surfaceGuard(SOS2::surfaceLock());
                // Before the page's first frame, the side bar's first.
                if (!hasPresented) {
                    bar.draw(*barCanvas, pageHeight, page.get());
                    user_surface_rect columns{0, 0, SOS2::barWidth, pageHeight};
                    sos2_surface_present(surfacePixels.data(), nullptr, &columns, 1);
                }
                shown = covered = true;
                coveredHeight = panelHeight();
                SOS2::Panel::draw(*panelCanvas, pageWidth, coveredHeight);
                user_surface_rect view{0, 0, pageWidth, pageHeight};
                presentView(presentedPixels, {}, &view, 1);
            }
            user_event events[64];
            int received = sos2_event_read(events, 64, USER_THREAD_WAIT_FOREVER);
            if (received < 0) return;
            for (int i = 0; i < received; ++i) {
                auto event = events[i];
                if (event.type == USER_EVENT_COMMAND) {
                    RunLoop::mainSingleton().dispatch(
                        [&] { SOS2::handleBrowserCommands(page.get()); });
                } else if (event.type == USER_EVENT_FOCUS || event.type == USER_EVENT_RESET) {
                    RunLoop::mainSingleton().dispatch([&input, event] { input.handle(event); });
                } else if (event.type == USER_EVENT_SURFACE) {
                    visible = event.y > 0;
                    if (visible && bar.route(event, page.get())) input.handle(event);
                } else if (event.type == USER_EVENT_KEY) {
                    SOS2::Panel::handle(event, pageWidth, panelHeight());
                } else if (event.type == USER_EVENT_POINTER || event.type == USER_EVENT_WHEEL) {
                    bool press = event.type == USER_EVENT_WHEEL ||
                                 (event.code == 1 && (event.flags & USER_EVENT_DOWN));
                    if (press && event.x < int(SOS2::barWidth)) continue;
                    event.x -= SOS2::barWidth;
                    SOS2::Panel::handle(event, pageWidth, panelHeight());
                }
            }
        }
        // A gesture the page had (a press that asked) ends with the panel's,
        // once the script is done.
        RunLoop::mainSingleton().dispatch([&input] {
            user_event cancel{};
            cancel.type = USER_EVENT_POINTER;
            cancel.flags = USER_EVENT_CANCEL;
            input.handle(cancel);
        });
    };
    uint64_t nextFrame = 0;
    uint32_t waitUs = 0;
    for (;;) {
        // The loop's sleep is its wait for events, which input ends at once.
        // Bound work per frame even when a device or page produces continuous
        // input.
        user_event events[64];
        int received = sos2_event_read(events, 64, std::exchange(waitUs, 0));
        if (received < 0) return 5;
        // Drive WebKit's actual event loop: timers, promise jobs and DOM events.
        RunLoop::cycle();
        SOS2::saveStorage();
        relieveMemory();
        for (int i = 0; i < received; ++i) {
            auto &event = events[i];
            if (event.type == USER_EVENT_COMMAND) {
                SOS2::handleBrowserCommands(page.get());
                continue;
            }
            if (event.type == USER_EVENT_SURFACE) {
                visible = event.y > 0;
                // Off the screen it keeps the rows it had.
                if (!visible) continue;
            }
            if (!bar.route(event, page.get())) continue;
            // The open panel takes the view's pointer, keys and wheel. A press
            // on it ends a gesture the page still had.
            if (SOS2::Panel::open() &&
                (event.type == USER_EVENT_POINTER || event.type == USER_EVENT_KEY ||
                 event.type == USER_EVENT_WHEEL)) {
                if (event.type == USER_EVENT_POINTER && (event.flags & USER_EVENT_DOWN) &&
                    event.code == 1) {
                    auto cancel = event;
                    cancel.flags = USER_EVENT_CANCEL;
                    input.handle(cancel);
                }
                SOS2::Panel::handle(event, pageWidth, panelHeight());
            } else input.handle(event);
        }
        if (page->isVisible() != visible) page->setIsVisible(visible);
        // The panel waits for the page's first frame, which carries the side
        // bar. Opened, changed or closed, it is presented whole, or the view's
        // own pixels are again.
        bool panelOpen = hasPresented && SOS2::Panel::open();
        presenter.setEnabled(visible && !panelOpen);
        if (panelOpen ? !covered || SOS2::Panel::stale() || coveredHeight != panelHeight()
                      : covered) {
            std::lock_guard surfaceGuard(SOS2::surfaceLock());
            covered = panelOpen;
            coveredHeight = panelHeight();
            if (panelOpen) SOS2::Panel::draw(*panelCanvas, pageWidth, coveredHeight);
            else {
                // What the page drew meanwhile is still in its damage, and a
                // scroll its pixels made goes with them.
                for (unsigned y = 0; y < pageHeight; ++y)
                    std::memcpy(presentedPixels + y * surfaceWidth, pixels + y * surfaceWidth,
                                pageWidth * 4);
                schedule.presentScroll = {};
                schedule.multipleScrolls = false;
            }
            user_surface_rect view{0, 0, pageWidth, pageHeight};
            if (presentView(presentedPixels, {}, &view, 1)) return 4;
        }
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
        if (compositor.active() && compositor.refinementDue(now)) schedule.updatePending = true;
        if (now >= nextFrame && frameWanted()) {
            // Schedule against frame start; work no longer adds a fixed sleep
            // to every frame. WebKit applies hidden-page animation/timer policy.
            nextFrame = now + 16667;
            // Frames that only run the compositor's own animations skip WebCore.
            bool update = schedule.updatePending || schedule.hasDamage() || !compositor.active() ||
                          !compositor.compositesWithoutUpdate();
            schedule.updatePending = false;
            if (update) {
                page->isolatedUpdateRendering();
                // Layer backings repaint inside WebCore's layer flush.
                if (compositor.active()) frame->view()->flushCompositingStateIncludingSubframes();
            }
            bool composited = compositor.active();
            if (!covered &&
                (composited ? compositor.needsComposite() || schedule.presentScroll.rect.width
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
                auto *canvas = surface->getCanvas();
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
                    auto composition = compositor.composite(*canvas);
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
                // The first frame is the whole surface, the side bar with it.
                bool first = !hasPresented;
                if (first) bar.draw(*barCanvas, pageHeight, page.get());
                auto scroll = std::exchange(schedule.presentScroll, user_surface_scroll{});
                if (std::exchange(schedule.multipleScrolls, false) || !hasPresented) scroll = {};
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
                        SOS2::appendChangedRegions(patches, pixels, presentedPixels, surfaceWidth,
                                                   {unsigned(rect.x()), unsigned(rect.y()),
                                                    unsigned(rect.width()),
                                                    unsigned(rect.height())});
                } else
                    patches = SOS2::changedRegions(pixels, presentedPixels, surfaceWidth, bounds);
                static_assert(SOS2::PixelDamageList::limit == USER_SURFACE_RECT_MAX);
                if (patches.count || scroll.rect.width) {
                    user_surface_rect damageRects[USER_SURFACE_RECT_MAX];
                    for (unsigned i = 0; i < patches.count; ++i) {
                        auto r = patches.rects[i];
                        damageRects[i] = {r.x, r.y, r.width, r.height};
                    }
                    // Neither a scroll nor rectangles: the whole surface.
                    if (first ? sos2_surface_present(surfacePixels.data(), nullptr, nullptr, 0)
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
        // A button of the bar came on or went dim (Back gained or lost an
        // address to go to, a selection came or went): the bar alone is drawn
        // again and presented.
        if (hasPresented && bar.stale(page.get())) {
            std::lock_guard surfaceGuard(SOS2::surfaceLock());
            bar.draw(*barCanvas, pageHeight, page.get());
            user_surface_rect columns{0, 0, SOS2::barWidth, pageHeight};
            if (sos2_surface_present(surfacePixels.data(), nullptr, &columns, 1)) return 4;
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
        if (frameWanted())
            delayUs = nextFrame > now ? std::min<uint64_t>(4000, nextFrame - now) : 1;
        // WebKit's queued work runs at once and its timers when due, not at
        // the end of a sleep: a request's reply and a zero timeout would each
        // wait up to 8 ms. Work that another thread queues during a sleep
        // waits for its end, as no call ends another thread's event wait.
        double workUs = RunLoop::mainSingleton().nextWorkTime().secondsSinceEpoch().microseconds();
        if (workUs < double(now + delayUs))
            delayUs = workUs > now ? uint64_t(std::ceil(workUs)) - now : 0;
        waitUs = uint32_t(delayUs);
    }
}
