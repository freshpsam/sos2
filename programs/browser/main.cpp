#include "config.h"
#include "desktop.h"
#include "settings.h"
#include "view.h"
#include "window.h"
#include "browser/network/strategies.h"
#include "browser/panels/panel.h"
#include "browser/storage/storage.h"
#include "browser/workers/service_workers.h"
#include "browser/workers/shared_workers.h"
#include "MediaPlayerPrivateSOS2.h"
#include <WebCore/BackForwardCache.h>
#include <WebCore/CachedResourceLoader.h>
#include <WebCore/Document.h>
#include <WebCore/DocumentResourceLoader.h>
#include <WebCore/DocumentView.h>
#include <WebCore/FrameLoader.h>
#include <WebCore/FrameLoadRequest.h>
#include <WebCore/LocalFrame.h>
#include <WebCore/LocalFrameInlines.h>
#include <WebCore/LocalFrameView.h>
#include <WebCore/MemoryRelease.h>
#include <WebCore/PlatformScreenSOS2.h>
#include <WebCore/ProcessCapabilities.h>
#include <WebCore/ProcessWarming.h>
#include <WebCore/ScriptController.h>
#include <WebCore/WebCodecsSOS2.h>
#include <JavaScriptCore/InitializeThreading.h>
#include <JavaScriptCore/Options.h>
#include <wtf/RunLoop.h>
#include <algorithm>
#include <cmath>
#include <bmalloc/mimalloc.h>
#include <sos2.h>

namespace SOS2 {
using namespace WebCore;

// A page's memory as SOS2 counts it (sos2_memory_info): what it maps, and
// what it may still map, the smaller of what its quota leaves and what the
// system's pool has free. WebKit's own pressure handler does not run here
// (ENABLE_PERIODIC_MEMORY_MONITOR is off), so the loop looks every 2 s, and
// with under 64 MiB left, or once a video lacks memory for its pictures,
// WebCore releases what it would under the system's pressure: caches, decoded
// images, compiled code, then a full collection.
// Last, mimalloc returns the freed memory that it kept for reuse. A page that
// stays large without growing is left alone: another release waits until it
// maps 32 MiB more or has under 16 MiB left. For a video that still lacks
// memory, another looks for what the page dropped since, after twice as long
// each time. Once 64 MiB are free again, the next shortage releases without
// that wait. Releases come at most every 10 s.
static void relieveMemory() {
    static MonotonicTime nextCheck, lastRelease;
    static Seconds retryAfter;
    static unsigned releasedAt;
    auto now = MonotonicTime::now();
    bool wanted = MediaPlayerPrivateSOS2::isMemoryWanted();
    if (now < nextCheck && !wanted) return;
    nextCheck = now + 2_s;
    user_memory_info info;
    if (sos2_memory_info(&info) < 0) return;
    uint64_t left = uint64_t(info.available_pages) * info.page_size;
    if (left >= 64 * MB && !wanted) {
        releasedAt = 0;
        return;
    }
    bool grew = !releasedAt || left < 16 * MB ||
                info.current_pages >= releasedAt + 32 * MB / info.page_size;
    if (now - lastRelease < (grew ? 10_s : retryAfter) || !(grew || wanted)) return;
    lastRelease = now;
    retryAfter = grew ? 10_s : retryAfter * 2;
    // The memory cache drops a picture without validators once it expired and
    // nothing uses it for a moment. When a document shows it again, only the
    // document knows what it decoded.
    for (auto &document : Document::allDocuments()) {
        for (auto &resource : document->cachedResourceLoader().allCachedResources().values())
            if (resource->isLoaded() && !resource->inCache()) resource->destroyDecodedData();
    }
    releaseMemory(Critical::Yes, Synchronous::Yes);
    releasedAt = sos2_memory_info(&info) < 0 ? 0 : info.current_pages;
}

static int run() {
    // Returning freed memory (MADV_DONTNEED) stops all the page's threads, so
    // mimalloc keeps it for reuse, for a day unless relieveMemory() asks.
    mi_option_set(mi_option_purge_delay, 24 * 60 * 60 * 1000);
    // The 64-bit engine's address space reservations, the JIT pool and the
    // structure heap, are cut from more than there is (USER_JIT_*, USER_HEAP_*)
    // to what pages use (ARM32 runs the interpreter unless sos2.jsc= turns
    // its JIT on). GC marking and the JIT worklist keep JavaScriptCore's
    // defaults: a marker per CPU the page can use and three compiler threads.
    // ScriptController's own JSC::initialize() below then does nothing.
    JSC::initialize([] {
#if CPU(ADDRESS64)
        JSC::Options::structureHeapSizeInKB() = 16 * 1024;
        static_assert(16 * MB < USER_JIT_END - USER_JIT_BASE, "the JIT's pool fits its window");
        JSC::Options::jitMemoryReservationSize() = 16 * MB;
        // WebAssembly checks each memory access: SOS2 sends no fault to a
        // signal handler, which unchecked "fast" memories rely on.
        JSC::Options::useWasmFaultSignalHandler() = false;
#elif ENABLE(JIT)
        // The ARMv7 JIT, which engine/patches/webkit.patch restores and
        // sos2.jsc= turns on: its pool and the two guard pages around it fit
        // ARM32's 16 MiB window, in one region, so that no jump needs an island.
        static_assert(8 * MB < USER_JIT_END - USER_JIT_BASE, "the JIT's pool fits its window");
        JSC::Options::jitMemoryReservationSize() = 8 * MB;
#endif
#if ENABLE(C_LOOP)
        // Each worker's interpreter reserves a stack of this size (x86):
        // the main thread's, not the default 5 MiB.
        JSC::Options::maxPerThreadStackUsage() = USER_STACK_TOP - USER_STACK_BOTTOM;
#endif
        // JavaScriptCore features WebKit keeps behind testable settings:
        // import defer, and WebAssembly's JS types (WebAssembly.Function,
        // the type() of a memory, table or global).
        JSC::Options::useImportDefer() = true;
        JSC::Options::useWasmJSTypes() = true;
        // A bad option stops here.
        if (auto options = engineOptions(); !options.empty())
            RELEASE_ASSERT(JSC::Options::setOptions(options.c_str()));
    });
    ScriptController::initializeMainThread();
    ProcessCapabilities::setCanUseAcceleratedBuffers(false);
    installPlatformStrategies();
    installSharedWorkers();
    installServiceWorkers();
    installWebCodecsSOS2();
    ProcessWarming::prewarmGlobally();
    // Back and Forward show a page left as it was, its scripts' state and
    // all, when WebCore's rules let it be kept (no unload handler, no media
    // playing, nothing still loading): one page, where WebKit keeps two with
    // half a gigabyte of memory; releaseMemory drops it.
    BackForwardCache::singleton().setMaxSize(1);
    // Pages see the view as their screen (PlatformScreenSOS2.cpp).
    setScreenWidthSOS2(viewRect.width());
    auto &view = *new View;
    if (!view.valid()) return 3;
    // The card's own page.
    front = &openWindow(view, nullptr, {}, {});
    {
        RefPtr frame = front->page->localMainFrame();
        auto url = initialBrowserURL(*front->page);
        frame->loader().load(FrameLoadRequest(*frame, ResourceRequest(WTF::move(url))));
    }

    bool wasVisible = false;
    // Whether a frame has work: a window's rendering update, or damage or
    // the compositor's own animations to show where nothing covers them.
    auto frameWanted = [&] {
        for (auto &window : windows)
            if (window->updatePending) return true;
        auto &compositor = front->compositor;
        bool changed = !view.damage.isEmpty() ||
                       (compositor.active() && compositor.needsComposite());
        return changed && !view.covered && (view.visible || !front->painted);
    };
    MonotonicTime nextFrame;
    uint32_t waitUs = 0;
    for (;;) {
        // The loop's sleep is its wait for events, which input ends at once.
        // Bound work per frame even when a device or page produces continuous
        // input.
        user_event events[64];
        int received = sos2_event_read(events, 64, std::exchange(waitUs, 0));
        if (received < 0) return 5;
        // Known before the page's scripts run: a dialog of theirs waits for
        // its answer within the cycle, and shows on a surface on screen.
        for (int i = 0; i < received; ++i)
            if (events[i].type == USER_EVENT_SURFACE) view.visible = events[i].y > 0;
        // Drive WebKit's actual event loop: timers, promise jobs and DOM events.
        RunLoop::cycle();
        saveStorage();
        relieveMemory();
        for (int i = 0; i < received; ++i) {
            auto &event = events[i];
            // Off the screen it keeps the rows it had.
            if (event.type == USER_EVENT_SURFACE && event.y <= 0) continue;
            // Switch and Close change the window in front at once.
            if (!view.bar.route(event, *front->page)) continue;
            if (event.type == USER_EVENT_SURFACE) resizeWindows(event);
            else if (event.type == USER_EVENT_FOCUS || event.type == USER_EVENT_RESET)
                focusWindows(event);
            // The open panel takes the view's pointer, keys and wheel. A press
            // on it ends a gesture the page still had.
            else if (Panel::open() &&
                     (event.type == USER_EVENT_POINTER || event.type == USER_EVENT_KEY ||
                      event.type == USER_EVENT_WHEEL)) {
                if (event.type == USER_EVENT_POINTER && (event.flags & USER_EVENT_DOWN) &&
                    event.code == 1) {
                    auto cancel = event;
                    cancel.flags = USER_EVENT_CANCEL;
                    front->input->handle(cancel);
                }
                Panel::handle(event, viewRect.width(), rowsInView());
            } else front->input->handle(event);
        }
        reapWindows(view);
        showFront(view);
        Panel::settle();
        settleKeyboard();
        for (size_t i = 0; i < windows.size(); ++i)
            if (RefPtr page = windows[i]->page; page->isVisible() != view.visible)
                page->setIsVisible(view.visible);
        // The panel waits for the page's first frame, which carries the side
        // bar. Opened, changed or closed, it is presented whole, or the view's
        // own pixels are again.
        bool panelOpen = view.hasPresented && Panel::open();
        view.presenter.setEnabled(view.visible && !panelOpen);
        if (!(panelOpen ? view.cover(*front->page, rowsInView()) : view.uncover())) return 4;
        // The shell and compositor retain the last presented page. Hidden-page
        // invalidations remain in view.damage; visibility alone only needs
        // a rendering update, not a full raster/upload of unchanged content.
        if (view.visible && !wasVisible) front->updatePending = true;
        wasVisible = view.visible;
        auto now = MonotonicTime::now();
        if (view.visible && view.refineAfter && now >= view.refineAfter) {
            // Skia's clipped curve coverage can differ by a few edge pixels
            // from an unclipped paint. Keep movement cheap, then refine once
            // after 150 ms without further scrolling. Start this interval after
            // the last paint, so a slow frame cannot trigger it mid-gesture.
            view.invalidate(viewRect);
            view.refineAfter = {};
        }
        if (front->compositor.active() && front->compositor.refinementDue(now))
            front->updatePending = true;
        if (now >= nextFrame && frameWanted()) {
            // Schedule against frame start; work no longer adds a fixed sleep
            // to every frame. WebKit applies hidden-page animation/timer policy.
            nextFrame = now + 16667_us;
            // The windows behind update too (their animation frames,
            // observers and layout), and paint nothing.
            for (size_t i = 0; i < windows.size(); ++i) {
                auto &window = *windows[i];
                if (&window == front || !std::exchange(window.updatePending, false)) continue;
                Ref page = *window.page;
                page->isolatedUpdateRendering();
                if (RefPtr frame = page->localMainFrame();
                    window.compositor.active() && frame && frame->view())
                    frame->view()->flushCompositingStateIncludingSubframes();
            }
            // The one in front paints, as it was before its rendering update.
            auto &window = *front;
            auto &compositor = window.compositor;
            Ref page = *window.page;
            RefPtr frame = page->localMainFrame();
            // Frames that only run the compositor's own animations skip WebCore.
            bool update = window.updatePending || !view.damage.isEmpty() ||
                          !compositor.active() || !compositor.compositesWithoutUpdate();
            window.updatePending = false;
            if (update) {
                page->isolatedUpdateRendering();
                // Layer backings repaint inside WebCore's layer flush.
                if (compositor.active()) frame->view()->flushCompositingStateIncludingSubframes();
            }
            if (!view.covered && (view.visible || !window.painted) && !view.paint(page, compositor))
                return 4;
        }
        if (!view.updateBar(*front->page)) return 4;
        publishBrowserState(*front->page);
        if (RefPtr frame = front->page->localMainFrame();
            !front->painted && !frame->loader().isLoading() &&
            !frame->loader().provisionalDocumentLoader() &&
            frame->document()->readyState() == Document::ReadyState::Complete)
            front->painted = true;
        // Keep timers, input and incremental network I/O responsive without
        // running layout, rasterization or framebuffer copies on an idle page.
        now = MonotonicTime::now();
        auto delay = frameWanted() ? std::clamp<Seconds>(nextFrame - now, 1_us, 4_ms) : 8_ms;
        // WebKit's queued work runs at once and its timers when due, not at
        // the end of a sleep: a request's reply and a zero timeout would each
        // wait up to 8 ms. Work that another thread queues during a sleep
        // waits for its end, as no call ends another thread's event wait.
        delay = std::clamp<Seconds>(RunLoop::mainSingleton().nextWorkTime() - now, 0_s, delay);
        waitUs = uint32_t(std::ceil(delay.microseconds()));
    }
}
}

int main() { return SOS2::run(); }
