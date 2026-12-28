#include "config.h"
#include "view.h"
#include "compositor.h"
#include "browser/panels/panel.h"
#include <WebCore/DocumentView.h>
#include <WebCore/FontRenderOptions.h>
#include <WebCore/GraphicsContextSkia.h>
#include <WebCore/LocalFrame.h>
#include <WebCore/LocalFrameInlines.h>
#include <WebCore/LocalFrameView.h>
#include <WebCore/Page.h>
#include <WebCore/PaintPhase.h>
#include <WebCore/PresentedFramesSOS2.h>
#include <WebCore/Scrollbar.h>
#include <skia/core/SkImage.h>
#include <sos2/system.h>
#include <algorithm>
#include <time.h>

namespace SOS2 {
using namespace WebCore;

// The kernel's copy of the surface as last presented (user_start.surface,
// read-only), and its start row as the last present returned it, under the
// surface lock as presents are.
static const uint32_t *const presentedSurface =
    reinterpret_cast<const uint32_t *>(sos2_start()->surface);
static int presentedStart;

// The kernel's copy of the view.
static PresentedRows presentedRows() {
    return {presentedSurface + barPixels, surfaceWidth, surfaceRows, presentedStart};
}

// Presents a scroll and then patches of the view, in its pixels, or, with
// neither, the whole surface; the side bar's columns lie before the view's 0.
// Keeps the start row the kernel returns. False when it refused the frame.
static bool present(const uint32_t *pixels, const Patches &patches,
                    const Scroll &scroll = {}) {
    auto onSurface = [](const IntRect &r) {
        return user_surface_rect{unsigned(r.x() + barPixels), unsigned(r.y()),
                                 unsigned(r.width()), unsigned(r.height())};
    };
    user_surface_scroll moved{};
    if (!scroll.rect.isEmpty())
        moved = {onSurface(scroll.rect), scroll.delta.width(), scroll.delta.height()};
    user_surface_rect rects[Patches::limit];
    for (unsigned i = 0; i < patches.count; ++i) rects[i] = onSurface(patches.rects[i]);
    int start = sos2_surface_present(pixels - barPixels, &moved, rects, patches.count);
    if (start >= 0) presentedStart = start;
    return start >= 0;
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

// Every surface draws text as WebKit's own layer tiles do (contrast and
// gamma from FontRenderOptions), so text keeps its weight across paths.
static sk_sp<SkSurface> viewSurface(uint32_t *pixels) {
    auto properties = FontRenderOptions::singleton().createSurfaceProps();
    return SkSurfaces::WrapPixels(
        SkImageInfo::Make(viewPixels.width(), surfaceRows, kBGRA_8888_SkColorType,
                          kPremul_SkAlphaType),
        pixels, surfaceWidth * 4, &properties);
}

// The bar, the panel and the view draw in CSS pixels, scaled to the surface's.
static std::unique_ptr<SkCanvas> scaledCanvas(uint32_t *pixels, unsigned width) {
    auto canvas = SkCanvas::MakeRasterDirect(
        SkImageInfo::Make(width, surfaceRows, kBGRA_8888_SkColorType, kPremul_SkAlphaType),
        pixels, surfaceWidth * 4);
    if (canvas) canvas->scale(deviceScale, deviceScale);
    return canvas;
}

View::View()
    : surfacePixels(surfaceWidth * surfaceRows), pixels(surfacePixels.data() + barPixels),
      surface(viewSurface(pixels)), barCanvas(scaledCanvas(surfacePixels.data(), barPixels)),
      barRows(surfaceRows), presenter(surface.get(), pixels) { }

bool View::valid() const { return presentedSurface && surface && barCanvas; }

// Moves of one rectangle within a frame add up to one, which the kernel
// (and VNC's CopyRect) makes once. False for a move it cannot make: of
// another rectangle, by so much that nothing stays, or of a copy that
// does not show the view.
bool View::retainScroll(const IntRect &area, IntSize delta) {
    if (!hasPresented || covered) return false;
    if (!presentScroll.rect.isEmpty()) {
        if (presentScroll.rect != area) return false;
        delta += presentScroll.delta;
    }
    Scroll sum{area, delta};
    if (sum.destination().isEmpty()) return false;
    presentScroll = delta.isZero() ? Scroll() : sum;
    return true;
}

static void boundDamage(Region &damage) {
    if (damage.gridSize() > 128) damage = Region(damage.bounds());
}

void View::invalidate(const IntRect &rect) {
    damage.unite(Region(intersection(rect, viewRect)));
    boundDamage(damage);
}

// A frame's scroll moves only the kernel's copy, as the frame is
// presented: the pixels it moves go stale here, read back from the
// kernel's where a frame needs them unpainted (restore). They move only by
// whole pixels of the surface's: what they show is then what a paint would
// draw there. Any other scroll is painted.
void View::scroll(const IntSize &delta, const IntRect &scrollRect, const IntRect &clipRect) {
    auto rect = intersection(intersection(scrollRect, clipRect), viewRect);
    if (rect.isEmpty() || delta.isZero()) return;
    IntSize pixels;
    auto area = toViewPixels(rect);
    if (painting || !wholePixels(delta, pixels) || Scroll{area, pixels}.destination().isEmpty())
        return invalidate(rect);
    scrolledSincePaint = true;
    refineAfter = {};
    if (!retainScroll(area, pixels)) return invalidate(rect);
    stale.unite(Region(area));
    // Pending content damage moves with the pixels. Preserve damage
    // outside the scroll clip and repaint newly exposed strips separately.
    Region bounds(rect), moved(damage);
    moved.intersect(bounds);
    damage.subtract(bounds);
    moved.translate(delta);
    moved.intersect(bounds);
    damage.unite(moved);
    Region exposed(bounds);
    exposed.subtract(Region(intersection(rect, IntRect(rect.location() + delta, rect.size()))));
    damage.unite(exposed);
    boundDamage(damage);
}

// Composited pages redraw moved layers themselves; the scroll only tells the
// kernel which presented pixels to reuse, keeping the patches small.
void View::hintScroll(const IntSize &delta, const IntRect &scrollRect, const IntRect &clipRect) {
    auto rect = intersection(intersection(scrollRect, clipRect), viewRect);
    IntSize pixels;
    if (!rect.isEmpty() && !delta.isZero() && wholePixels(delta, pixels))
        retainScroll(toViewPixels(rect), pixels);
}

// Gives the view's stale pixels in `region` what the kernel's copy holds
// there once a scroll is presented. Under the surface lock.
void View::restore(Region region, const Scroll &scroll) {
    region.intersect(stale);
    if (region.isEmpty()) return;
    stale.subtract(region);
    surface->notifyContentWillChange(SkSurface::kRetain_ContentChangeMode);
    Region moved(scroll.destination()), rest(region);
    region.intersect(moved);
    rest.subtract(moved);
    restorePixels(pixels, presentedRows(), region, scroll.delta);
    restorePixels(pixels, presentedRows(), rest);
}

// The view whole, without what a scroll of the last window left for the
// kernel to move.
void View::show(LayerCompositor &compositor) {
    std::lock_guard surfaceGuard(surfaceLock());
    compositor.invalidateAll();
    presenter.setCompositor(&compositor);
    stale = Region();
    presentScroll = {};
    damage = Region(viewRect);
    scrolledSincePaint = false;
    refineAfter = {};
}

bool View::paint(Page &page, LayerCompositor &compositor) {
    if (compositor.active() ? !compositor.needsComposite() && presentScroll.rect.isEmpty()
                            : damage.isEmpty())
        return true;
    // A canvas drawn on in frame after frame gets a layer (PresentedFramesSOS2.h).
    ++presentedFramesSOS2;
    // The video presenter draws into the surface and presents too.
    std::lock_guard surfaceGuard(surfaceLock());
    return presentFrame(page, draw(*page.localMainFrame(), compositor));
}

// Paints the damage, or has the compositor draw what its layers changed. The
// view's pixels that may differ from the kernel's copy now.
Region View::draw(LocalFrame &frame, LayerCompositor &compositor) {
    bool composited = compositor.active();
    // Retain the rest of the backing store. Invalidations raised by
    // paint itself remain queued for the following frame.
    auto painted = std::exchange(damage, Region());
    // The strips a fast scroll exposed paint apart even when dense;
    // the idle refinement reconciles Skia's clip-dependent coverage
    // of curved edges.
    bool strips = !composited && std::exchange(scrolledSincePaint, false);
    if (!composited) coalesce(painted, !strips);
    auto rectangles = painted.rects();
    auto *canvas = surface->getCanvas();
    // The main frame fills every rect it paints with its opaque base
    // background first. Clear only where it returns without painting
    // (no render tree yet, layout pending), so old pixels never stay.
    auto &view = *frame.view();
    bool paintsBackground = frame.contentRenderer() && view.layoutContext().inPaintableState() &&
                            !view.needsLayout();
    painting = true;
    // Only the compositor's damage changed: it draws it, or leaves
    // it to be painted flattened below.
    bool flatten = false;
    if (composited) {
        auto composition = compositor.composite(*canvas);
        flatten = composition.flatten;
        rectangles = composition.damage.rects();
    }
    if (!composited || flatten) {
        // A composited tree the compositor cannot draw paints flattened.
        auto behavior = view.paintBehavior();
        if (composited) view.setPaintBehavior(behavior | PaintBehavior::FlattenCompositingLayers);
        for (const auto &rect : rectangles) {
            // Every pixel the rectangle touches, painted whole (gridArea).
            auto pixels = toViewPixels(rect);
            auto area = gridArea(pixels);
            canvas->save();
            canvas->clipIRect(pixels);
            canvas->scale(deviceScale, deviceScale);
            if (!paintsBackground) canvas->clear(SK_ColorWHITE);
            {
                GraphicsContextSkia context(*canvas, RenderingMode::Unaccelerated,
                                            RenderingPurpose::Snapshot);
                view.paint(context, area);
                if (composited) paintLayeredScrollbars(view, context, area);
            }
            canvas->restore();
        }
        if (composited) view.setPaintBehavior(behavior);
    }
    // What was drawn holds the frame's own pixels.
    Region drawn;
    for (const auto &rect : rectangles) drawn.unite(Region(toViewPixels(rect)));
    stale.subtract(drawn);
    // A scroll hint shifts every presented pixel in its rectangle,
    // so then the whole view is compared.
    if (composited && !presentScroll.rect.isEmpty()) drawn = Region(viewPixels);
    painting = false;
    if (!composited && painted.totalArea() == viewRect.size().unclampedArea()) refineAfter = {};
    else if (strips) refineAfter = MonotonicTime::now() + refineDelay;
    return drawn;
}

// Presents what differs from the kernel's copy in the pixels drawn, after the
// frame's scroll.
bool View::presentFrame(Page &page, Region drawn) {
    // The first frame is the whole surface, the side bar with it.
    bool first = !hasPresented;
    if (first) drawBar(page);
    auto scroll = std::exchange(presentScroll, Scroll());
    bool scrolled = !scroll.rect.isEmpty();
    Region moved(scroll.destination());
    Patches patches;
    // A scroll of every row by rows, as the page's own is (its
    // columns leave out an overlay scrollbar's), goes as one of the
    // whole surface, side bar too, which the kernel makes by moving
    // its copy's start row instead of its pixels (user_abi.h): what
    // the page's scroll does not move is compared as well.
    bool rotated = scrolled && !scroll.delta.width() && !scroll.rect.y() &&
                   scroll.rect.height() == surfaceRows;
    if (!first && rotated) {
        Region rest(viewPixels);
        rest.subtract(moved);
        restore(rest);
        drawn.unite(rest);
        appendChanged(patches, pixels, presentedRows(), drawn, scroll.delta);
        appendChangedRows(patches, barRows, -barPixels, scroll.delta.height());
    } else if (!first) {
        // Only what was drawn can differ from the kernel's copy as
        // the scroll leaves it.
        restore(drawn, scroll);
        Region rest(drawn);
        drawn.intersect(moved);
        rest.subtract(moved);
        appendChanged(patches, pixels, presentedRows(), drawn, scroll.delta);
        appendChanged(patches, pixels, presentedRows(), rest);
    }
    if (!first && !patches.count && !scrolled) return true;
    // Merged patches reach past what was compared: stale
    // pixels there go as the kernel's copy will hold them.
    Region sent;
    for (unsigned i = 0; i < patches.count; ++i) sent.unite(Region(patches.rects[i]));
    restore(sent, scroll);
    if (rotated) scroll.rect = {-barPixels, 0, surfaceWidth, surfaceRows};
    if (!present(pixels, patches, scroll)) return false;
    return hasPresented = true;
}

void View::drawBar(Page &page) {
    bar.draw(*barCanvas, page);
    rowIds(surfacePixels.data(), surfaceWidth, barPixels, surfaceRows, barRows.data());
}

// A button of the bar came on or went dim (Back gained or lost an address to
// go to, a selection came or went): the bar alone is drawn again and presented.
bool View::updateBar(Page &page) {
    if (!hasPresented || !bar.stale(page)) return true;
    std::lock_guard surfaceGuard(surfaceLock());
    drawBar(page);
    IntRect columns(-barPixels, 0, barPixels, surfaceRows);
    return present(pixels, {{columns}, 1});
}

// An open panel (panels/panel.h) covers the view, drawn over a copy of
// the pixels last presented: the page's own stay as they were, and its
// frames run without painting, their damage kept, until it closes. It is
// drawn on the rows in view, fewer while the touch keyboard is up, and again
// when it or they changed.
bool View::cover(Page &page, int height) {
    if (covered && !Panel::stale() && coveredHeight == height) return true;
    std::lock_guard surfaceGuard(surfaceLock());
    // Before the page's first frame, an empty page with the side
    // bar: the kernel takes a first frame whole.
    if (!hasPresented) {
        std::ranges::fill(surfacePixels, 0xffffffff);
        drawBar(page);
        hasPresented = present(pixels, {});
    }
    covered = true;
    coveredHeight = height;
    if (!panelCanvas) {
        // The view's own pixels, as the frame's scroll will leave them,
        // come back whole once it closes.
        restore(Region(viewPixels), presentScroll);
        panelSurface.resize(surfaceWidth * surfaceRows);
        restorePixels(panelSurface.data() + barPixels, presentedRows(), Region(viewPixels));
        panelCanvas = scaledCanvas(panelSurface.data() + barPixels, viewPixels.width());
        if (!panelCanvas) return false;
    }
    Panel::draw(*panelCanvas, viewRect.width(), height);
    return present(panelSurface.data() + barPixels, {{viewPixels}, 1});
}

// What the page drew meanwhile is still in its damage, and a scroll its
// pixels made goes with them.
bool View::uncover() {
    if (!covered) return true;
    std::lock_guard surfaceGuard(surfaceLock());
    covered = false;
    panelCanvas.reset();
    std::vector<uint32_t>().swap(panelSurface);
    presentScroll = {};
    return present(pixels, {{viewPixels}, 1});
}

void VideoPresenter::setEnabled(bool enabled) {
    if (m_enabled.exchange(enabled, std::memory_order_relaxed) == enabled || !enabled) return;
    presentationsMade.fetch_add(1, std::memory_order_release);
    presentationsMade.notify_all();
}

// Without a presentation to show, it sleeps until the next one.
void VideoPresenter::run() {
    for (;;) {
        unsigned made = presentationsMade.load(std::memory_order_acquire);
        bool valid = false, playing = false;
        if (m_enabled.load(std::memory_order_relaxed)) {
            std::lock_guard lock(surfaceLock());
            // Disabled while it waited: whatever covers the view now
            // (panels/panel.h) took the lock after disabling it.
            valid = m_enabled.load(std::memory_order_relaxed) && m_compositor &&
                    m_compositor->presentation().valid;
            if (valid) playing = presentFrame();
        }
        if (!valid) {
            presentationsMade.wait(made, std::memory_order_acquire);
            continue;
        }
        // A quarter of a display frame while a video plays.
        struct timespec delay = {0, (playing ? 4 : 20) * 1000000L};
        nanosleep(&delay, nullptr);
    }
}

// Under the surface lock, with a valid presentation. True while the
// video's time goes on.
bool VideoPresenter::presentFrame() {
    auto &p = m_compositor->presentation();
    auto &renderer = *p.renderer;
    renderer.advance();
    bool playing = renderer.timeIsProgressing();
    auto frame = renderer.currentFrame();
    auto image = frame && frame != p.shown ? frame->platformImage() : nullptr;
    if (!image || image->width() != p.frameSize.width() ||
        image->height() != p.frameSize.height())
        return playing;
    m_surface->notifyContentWillChange(SkSurface::kRetain_ContentChangeMode);
    auto canvas = SkCanvas::MakeRasterDirect(m_surface->imageInfo(), m_pixels, surfaceWidth * 4);
    if (!canvas) return playing;
    canvas->clipIRect(p.rect);
    SkPaint copy;
    copy.setBlendMode(SkBlendMode::kSrc);
    drawFrame(*canvas, image, p.frameRect, copy);
    if (p.overlaid)
        canvas->drawImage(
            SkImages::RasterFromPixmap(m_compositor->overlay().pixmap(), nullptr, nullptr), 0, 0);
    if (!present(m_pixels, {{p.rect}, 1})) {
        // The next composite draws the frame again and presents it.
        p.valid = false;
        return playing;
    }
    p.shown = WTF::move(frame);
    return playing;
}
}
