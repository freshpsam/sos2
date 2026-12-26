#pragma once
// The view: the surface's columns right of the side bar's (scale.h), where the
// window in front (window.h) shows its page or an open panel (panels/panel.h).
// Everything here works in the view's own coordinates and only presenting
// adds the bar's width. Damage is in CSS pixels, frames in the surface's.
#include "browser/panels/bar.h"
#include "pixels.h"
#include "scale.h"
#include <skia/core/SkCanvas.h>
#include <skia/core/SkSurface.h>
#include <wtf/MonotonicTime.h>
#include <atomic>
#include <memory>
#include <thread>
#include <vector>

namespace WebCore {
class LocalFrame;
class Page;
}

namespace SOS2 {
class LayerCompositor;

// A frame's one scroll: the pixels of rect move by delta within it.
struct Scroll {
    IntRect rect;
    IntSize delta;
    IntRect destination() const { return scrollDestination(rect, delta); }
};

// Shows a playing video's new frames while the main thread runs the page's
// scripts, which on a busy page (YouTube's watch page on the Nexus 5) leave
// it few composites: draws each frame where the last composite left the
// video (VideoPresentation), blends the layers above it there, and
// presents that rectangle. Never destroyed: its thread may run as the
// process ends.
class VideoPresenter {
public:
    VideoPresenter(SkSurface *surface, uint32_t *pixels) : m_surface(surface), m_pixels(pixels) {
        std::thread([this] { run(); }).detach();
    }

    // The window in front's, under the surface lock; none once it closed.
    void setCompositor(LayerCompositor *compositor) { m_compositor = compositor; }

    // While the page shows, and nothing covers it.
    void setEnabled(bool);

private:
    void run();
    bool presentFrame();

    LayerCompositor *m_compositor = nullptr;
    SkSurface *const m_surface;
    uint32_t *const m_pixels;
    std::atomic<bool> m_enabled{false};
};

// The view's paints and presents, for the window in front (Window), with the
// side bar beside it in the surface and an open panel over it. There is one,
// never destroyed, like the presenter in it.
class View {
    // The surface's pixels; the view's from barPixels.
    std::vector<uint32_t> surfacePixels;
    uint32_t *const pixels;
    sk_sp<SkSurface> surface;
    // The bar's rows numbered, the same pixels the same number (rowIds): a
    // scroll of the whole surface moves the kernel's copy of the bar too,
    // and which rows it changes follows from them.
    std::unique_ptr<SkCanvas> barCanvas;
    std::vector<uint32_t> barRows;
    // What an open panel is drawn on (cover), and the rows it was drawn on.
    std::vector<uint32_t> panelSurface;
    std::unique_ptr<SkCanvas> panelCanvas;
    int coveredHeight = 0;
    // The frame's one scroll, in the view's pixels, which the kernel makes in
    // its copy as the frame is presented.
    Scroll presentScroll;
    // The view's pixels (the surface's, not CSS) that a scroll moved in the
    // kernel's copy alone and nothing painted since: they are stale here
    // until restored from it.
    Region stale;
    // Whether the page scrolled since it was last painted: it paints strips.
    bool scrolledSincePaint = false;
    bool painting = false;

    bool retainScroll(const IntRect &area, IntSize delta);
    void restore(Region, const Scroll & = {});
    void drawBar(WebCore::Page &);
    Region draw(WebCore::LocalFrame &, LayerCompositor &);
    bool presentFrame(WebCore::Page &, Region drawn);

public:
    View();
    // Whether the process has a surface to show.
    bool valid() const;

    // The CSS pixels to paint, and when to paint them all once more, at rest
    // after a scroll.
    Region damage{viewRect};
    MonotonicTime refineAfter;
    // Whether the surface is on screen, as its events say: a new process
    // finds one waiting. Whether a frame was presented, and whether a panel
    // or a dialog covers the view in the kernel's copy instead.
    bool visible = false, hasPresented = false, covered = false;
    SideBar bar;
    VideoPresenter presenter;

    // What WebCore tells of a page painted directly, and of a scroll of a
    // composited one.
    void invalidate(const IntRect &);
    void scroll(const IntSize &delta, const IntRect &scrollRect, const IntRect &clipRect);
    void hintScroll(const IntSize &delta, const IntRect &scrollRect, const IntRect &clipRect);

    // Another window comes to the front.
    void show(LayerCompositor &);

    // These present, each if it has anything to: a frame of the window in
    // front, the side bar alone, the open panel in place of the page, and the
    // page's own pixels again once it closed. False when the kernel refused.
    bool paint(WebCore::Page &, LayerCompositor &);
    bool updateBar(WebCore::Page &);
    bool cover(WebCore::Page &, int height);
    bool uncover();
};
}
