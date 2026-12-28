#pragma once
// Layer compositing. When WebCore composites (CSS transform or opacity
// animations, will-change), the page's compositor draws the layer tree into
// the page surface instead of view.cpp painting the view directly. Moving
// or fading a layer then costs a composite instead of a repaint. Pages without
// composited layers keep the direct paint path.
//
// Each layer the viewport shows paints into its own Skia bitmap during
// WebCore's layer flush, and each frame draws the layer tree with its
// transforms, opacity and clips where it changed. A video has a layer of its
// own, into which the compositor draws the player's current frame, so new
// frames repaint nothing.
#include <WebCore/Color.h>
#include <WebCore/FloatRect.h>
#include <WebCore/FloatRoundedRect.h>
#include <WebCore/GraphicsLayer.h>
#include <WebCore/GraphicsLayerFactory.h>
#include <WebCore/IntRect.h>
#include <WebCore/NativeImage.h>
#include <WebCore/Region.h>
#include <WebCore/TransformationMatrix.h>
#include <skia/core/SkBitmap.h>
#include <wtf/HashSet.h>
#include <wtf/MonotonicTime.h>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include "MediaRendererSOS2.h"

class SkCanvas;
class SkPaint;

namespace WebCore {
class MediaPlayer;
}

namespace SOS2 {

class LayerCompositor;

// A video frame drawn unfiltered over pixels of the surface's, as the
// composite and the video presenter both draw it, pixel for pixel.
void drawFrame(SkCanvas &, const WebCore::PlatformImagePtr &, const WebCore::IntRect &pixels,
               const SkPaint &);

// What a composite changed: the damage, in surface coordinates, as rectangles
// to draw (SOS2::coalesce). When the compositor cannot draw the tree it
// draws nothing, and the caller paints the damage with the layers flattened.
struct Composition {
    WebCore::Region damage;
    bool flatten{false};
};

// How long after a scroll's last paint the strips it painted apart are painted
// again whole, here (refinementDue) and in a direct paint (view.cpp).
constexpr Seconds refineDelay = 150_ms;

// The page surface's lock: the main thread holds it while it paints,
// composites, scrolls or presents the surface, the video presenter
// (view.h) while it draws a frame into it and presents that.
std::recursive_mutex &surfaceLock();

// Counts the presentations made valid, which the presenter waits on while
// it has none (std::atomic::wait).
extern std::atomic<unsigned> presentationsMade;

// A playing video as the last composite left it in the surface, for the
// video presenter, which draws and presents the video's new frames while the
// main thread runs scripts: the video's whole-pixel rectangle, where its
// frames go, its renderer, and the layers above it within the rectangle
// (YouTube's player keeps some there), drawn apart into the compositor's
// overlay() to blend over each frame. Until a composite draws anything else
// into the rectangle, the surface holds there what the presenter draws: the
// changes WebCore makes meanwhile show at that composite. Under surfaceLock().
struct VideoPresentation {
    bool valid{false};
    WebCore::IntRect rect;      // the surface's pixels (scale.h)
    WebCore::IntRect frameRect; // where frames go: at most a pixel from frameSize a side
    WebCore::IntSize frameSize; // the frames shown, drawn unfiltered
    RefPtr<WebCore::MediaRendererSOS2> renderer;
    bool overlaid{false};               // overlay() holds layers over rect
    RefPtr<WebCore::NativeImage> shown; // the frame the surface holds in rect
};

// A layer's contents live in one bitmap ("cover") while the viewport shows any
// of it: the whole layer when it is at most twice the viewport, otherwise only
// the part the viewport shows, as for the document's root contents. Moving the
// cover keeps overlapping pixels; layers out of view keep none.
class CompositingLayer final : public WebCore::GraphicsLayer {
public:
    CompositingLayer(Type, WebCore::GraphicsLayerClient &, LayerCompositor &);
    ~CompositingLayer() final;

    void setNeedsDisplay() final;
    void setNeedsDisplayInRect(const WebCore::FloatRect &,
                               ShouldClipToLayer = ShouldClipToLayer::Clip) final;

    void addChild(Ref<WebCore::GraphicsLayer> &&) final;
    void setMaskLayer(RefPtr<WebCore::GraphicsLayer> &&) final;
    void setReplicatedByLayer(RefPtr<WebCore::GraphicsLayer> &&) final;

    void setPosition(const WebCore::FloatPoint &) final;
    void setAnchorPoint(const WebCore::FloatPoint3D &) final;
    void setSize(const WebCore::FloatSize &) final;
    void setBoundsOrigin(const WebCore::FloatPoint &) final;
    void syncBoundsOrigin(const WebCore::FloatPoint &) final;
    void setTransform(const WebCore::TransformationMatrix &) final;
    void setChildrenTransform(const WebCore::TransformationMatrix &) final;
    void setPreserves3D(bool) final;
    void setMasksToBounds(bool) final;
    void setDrawsContent(bool) final;
    void setContentsVisible(bool) final;
    void setContentsOpaque(bool) final;
    void setBackfaceVisibility(bool) final;
    void setOpacity(float) final;
    void setBlendMode(WebCore::BlendMode) final;
    void setBackgroundColor(const WebCore::Color &) final;
    void setContentsRect(const WebCore::FloatRect &) final;
    void setContentsClippingRect(const WebCore::FloatRoundedRect &) final;
    void setContentsRectClipsDescendants(bool) final;
    void setContentsToSolidColor(const WebCore::Color &) final;
    // A video: the player's frames, drawn in the contents rectangle
    // (MediaPlayerPrivateSOS2::supportsAcceleratedRendering).
    void setContentsToPlatformLayer(PlatformLayer *, ContentsLayerPurpose) final;

    bool usesContentsLayer() const final { return m_solidColor.isValid() || m_showsVideo; }

    // Declined, so WebCore paints filters and images into the layer itself.
    // Backdrop filters are not drawn, as without compositing.
    bool setFilters(const WebCore::FilterOperations &) final { return false; }

    bool setBackdropFilters(const WebCore::FilterOperations &) final { return false; }

    bool shouldDirectlyCompositeImage(WebCore::Image *) const final { return false; }

    void flushCompositingState(const WebCore::FloatRect &visibleRect) final;

private:
    friend class LayerCompositor;
    void willModifyChildren() final;
    void noteChange();
    RefPtr<WebCore::MediaPlayer> videoPlayer() const;
    RefPtr<WebCore::NativeImage> currentVideoFrame() const;
    RefPtr<WebCore::MediaRendererSOS2> videoRenderer() const;

    // The clip a layer sets on its children: its contents clipping rectangle,
    // or its bounds when it masks to them.
    struct ChildClip {
        WebCore::FloatRoundedRect rect;
        WebCore::TransformationMatrix matrix;
    };
    std::optional<ChildClip> childClip() const;

    LayerCompositor &m_compositor;
    WebCore::Color m_solidColor;
    bool m_showsVideo{false};
    bool m_reached{false};                     // in the tree the last update walked
    RefPtr<WebCore::NativeImage> m_videoFrame; // the frame drawn
    WebCore::FloatRect m_videoBounds;          // surface coordinates, clipped
    WebCore::TransformationMatrix m_combined;  // layer coordinates to the page surface
    WebCore::FloatRect m_subtreeBounds;        // surface coordinates, clipped
    // Layer coordinates of m_backing, whose pixels are those of the layer's
    // own grid, on which layer point p is S·p pixels from the layer's origin,
    // that it touches (gridPixels).
    WebCore::IntRect m_cover;
    WebCore::IntRect m_wantedCover; // what this update gives it
    SkBitmap m_backing;
    WebCore::Region m_dirty;          // layer coordinates
    bool m_coverMoved{false};         // strips were painted since the last full repaint
    bool m_changed{true};             // properties changed since the last composite
    WebCore::FloatRect m_drawnBounds; // m_subtreeBounds at the last composite
    // The backing as a composite draws it under a matrix that is more than a
    // whole-pixel translation: resampled once into the surface's pixels and
    // blended from there, composite after composite, while neither the
    // backing's pixels nor the matrix change (LayerCompositor::placed). A
    // still, turned layer over one that changes in every frame is drawn again
    // with each of that one's frames. The copy is made by the first composite
    // after the one that found the layer so, not by that one's second draw.
    struct Placed {
        SkBitmap pixels;                      // premultiplied, the surface's
        WebCore::IntPoint at;                 // their corner on the surface
        WebCore::TransformationMatrix matrix; // m_combined and m_painted
        unsigned painted{0};                  // at the last draw
        uint64_t composite{0}; // m_composites when a draw first found these
        bool seen{false};
    };
    Placed m_placed;
    unsigned m_painted{0}; // counts the changes of the backing's pixels
};

// What the view (view.h) drives each frame. The tree's geometry and damage
// are in the view's CSS pixels; the canvas, the overlay and the presentation
// are in the surface's (scale.h).
class LayerCompositor {
public:
    LayerCompositor();

    WebCore::GraphicsLayerFactory &factory() { return m_factory; }

    void setRoot(WebCore::GraphicsLayer *);

    bool active() const { return !!m_root; }

    void changed() { m_changed = true; }

    // The next composite draws the whole viewport: its window came to the
    // front (window.h), over another's pixels.
    void invalidateAll();

    // Under surfaceLock(), as is the overlay.
    VideoPresentation &presentation() { return m_presentation; }

    const SkBitmap &overlay() const { return m_overlay; }

    // Main thread, when the presented video's layer goes or cannot be drawn.
    void invalidatePresentation();

    bool needsComposite() const;

    // New video frames alone are drawn without a WebCore rendering update.
    bool compositesWithoutUpdate() const { return !m_changed; }

    // Strip paints after scrolling are redone in one paint once movement stops.
    bool refinementDue(MonotonicTime now) const { return m_refineAfter && now >= m_refineAfter; }

    // Draws the layers into the canvas where they changed since the last
    // composite. Flattened when a layer needs a feature this compositor lacks
    // (mask, replica, blend mode) or the backings would exceed the memory
    // budget: that damage is then left to the caller to paint.
    Composition composite(SkCanvas &);

private:
    friend class CompositingLayer;

    class Factory final : public WebCore::GraphicsLayerFactory {
    public:
        explicit Factory(LayerCompositor &compositor) : m_compositor(compositor) { }

        Ref<WebCore::GraphicsLayer> createGraphicsLayer(WebCore::GraphicsLayerType,
                                                        WebCore::GraphicsLayerClient &) final;

    private:
        LayerCompositor &m_compositor;
    };

    void update(CompositingLayer &root, const WebCore::FloatRect &viewport);
    void updateLayer(CompositingLayer &, const WebCore::TransformationMatrix &parentForChildren,
                     const WebCore::FloatRect &clip);
    void updateBackings(CompositingLayer &, bool refine);
    bool moveCover(CompositingLayer &, const WebCore::IntRect &cover);
    void paintDirty(CompositingLayer &);
    void releaseBacking(CompositingLayer &);
    // The layer's placed copy, or null where its backing is to be drawn
    // straight: made by a later composite that finds the layer as one did.
    const SkBitmap *placed(CompositingLayer &);
    void releasePlaced(CompositingLayer &); // and it is to be found anew
    void redrawAll();
    // Damage from the presented video's own new frames leaves the overlay be.
    void addDamage(const WebCore::FloatRect &, bool presentedFrame = false);
    bool takeVideoFrame(CompositingLayer &);
    void findOccluder(CompositingLayer &, const WebCore::IntRect &damage,
                      Vector<CompositingLayer *> &path);
    bool coversOpaquely(const CompositingLayer &, const WebCore::IntRect &damage) const;
    void drawLayer(SkCanvas &, CompositingLayer &, const WebCore::IntRect &damage);
    void drawContents(SkCanvas &, CompositingLayer &, float alpha);
    void updatePresentation();
    void preparePresentation();

    Factory m_factory{*this};
    RefPtr<WebCore::GraphicsLayer> m_root;
    MonotonicTime m_refineAfter;
    WebCore::Region m_damage; // surface coordinates
    bool m_changed{true};
    bool m_unsupported{false};
    bool m_flatten{false};      // the caller paints the layers flattened
    uint64_t m_backingBytes{0}; // all layers' backings, held within the memory budget
    uint64_t m_placedBytes{0};  // all layers' placed copies, a sixth of the budget at most
    uint64_t m_composites{0};   // counts composite()'s calls, for Placed::composite
    uint64_t m_wantedBytes{0};  // what this update's covers need
    uint64_t m_budget;          // lowered for a while when memory runs out
    MonotonicTime m_budgetRetryAt;
    HashSet<CompositingLayer *> m_videoLayers; // polled for new frames
    // Where drawLayer is to start: the path from the root to the topmost layer
    // that hides all of the rectangle drawn, or to the presented video, whose
    // own contents are left out (m_above). Empty once reached.
    Vector<CompositingLayer *> m_start;
    bool m_above{false}, m_drew{false}; // m_drew: any layer's contents
    VideoPresentation m_presentation;
    CompositingLayer *m_presentedVideo{nullptr}; // its layer, while it has a renderer
    WebCore::IntRect m_presentedRect;            // m_presentation.rect in CSS pixels
    bool m_presentationStale{false};             // damage reached its rectangle
    SkBitmap m_overlay; // the surface's pixels, transparent but over the video
};
}
