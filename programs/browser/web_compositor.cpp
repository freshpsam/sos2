#include "config.h"
#include "web_compositor.h"

#include "web_clock.h"
#include "web_scale.h"
#include "web_scrolling.h"
#include "MediaPlayerPrivateSOS2.h"
#include <WebCore/FloatQuad.h>
#include <WebCore/FloatRoundedRect.h>
#include <WebCore/FontRenderOptions.h>
#include <WebCore/GraphicsContextSkia.h>
#include <WebCore/GraphicsLayerClient.h>
#include <WebCore/HTMLVideoElement.h>
#include <WebCore/LayoutRect.h>
#include <WebCore/MediaPlayer.h>
#include <WebCore/RenderLayer.h>
#include <WebCore/RenderLayerBacking.h>
#include <WebCore/RenderVideo.h>
#include <skia/core/SkCanvas.h>
#include <skia/core/SkImage.h>
#include <skia/core/SkM44.h>
#include <skia/core/SkRRect.h>
#include <skia/core/SkSamplingOptions.h>
#include <cmath>

namespace SOS2 {
using namespace WebCore;

namespace {
// Every backing is RAM the page keeps; beyond this the layers are painted
// flattened. A backing the page cannot get lowers the budget for a while.
constexpr uint64_t backingBudgetBytes = 24 * 1024 * 1024;
constexpr uint64_t budgetRetryUs = 5000000;
constexpr uint64_t refineDelayUs = 150000;

// Whether a layer's contents clip cuts anything from its contents: rounded
// corners, or a rectangle smaller than they are.
bool clipsContents(const FloatRoundedRect &clip, const FloatRect &contents) {
    return clip.hasNonZeroRadii() || !clip.rect().contains(contents);
}

// The budget holds the same CSS area at any scale.
uint64_t budgetBytes() {
    return uint64_t(double(backingBudgetBytes) * deviceScale() * deviceScale());
}

SkRect toPixels(const FloatRect &css) {
    float s = deviceScale();
    return SkRect::MakeXYWH(css.x() * s, css.y() * s, css.width() * s, css.height() * s);
}

// Whether a layer's matrix only translates it: the composite then draws it at
// whole pixels (drawingMatrix).
bool translatesOnly(const TransformationMatrix &matrix) {
    return matrix.isIdentityOrTranslation() && !matrix.m43();
}

// The whole pixels of the surface's that such a matrix moves a layer by.
IntSize deviceOffset(const TransformationMatrix &matrix) {
    float s = deviceScale();
    return {int(std::round(s * matrix.m41())), int(std::round(s * matrix.m42()))};
}

// Under a translation, the surface's pixels a rectangle of the layer's
// covers: its edges rounded as a clip's are.
IntRect pixelRect(const TransformationMatrix &matrix, const FloatRect &rect) {
    float s = deviceScale();
    auto offset = deviceOffset(matrix);
    int x0 = offset.width() + clipEdge(s * rect.x()), y0 = offset.height() + clipEdge(s * rect.y());
    int x1 = offset.width() + clipEdge(s * rect.maxX()),
        y1 = offset.height() + clipEdge(s * rect.maxY());
    return {x0, y0, x1 - x0, y1 - y0};
}
}

TransformationMatrix LayerCompositor::childClipTransform(const CompositingLayer &layer,
                                                         bool clipsToContents) {
    auto matrix = layer.m_combined;
    if (!clipsToContents) matrix.translate(layer.boundsOrigin().x(), layer.boundsOrigin().y());
    return matrix;
}

void drawFrame(SkCanvas &canvas, const PlatformImagePtr &image, const IntRect &pixels,
               const SkPaint &paint) {
    canvas.drawImageRect(image, SkRect::Make(image->bounds()), SkRect::Make(SkIRect(pixels)),
                         SkSamplingOptions(), &paint, SkCanvas::kFast_SrcRectConstraint);
}

std::atomic<unsigned> presentationsMade;

std::recursive_mutex &surfaceLock() {
    // Never destroyed: the video presenter may wait on it as the process ends.
    static auto *lock = new std::recursive_mutex;
    return *lock;
}

Ref<GraphicsLayer> LayerCompositor::Factory::createGraphicsLayer(GraphicsLayerType type,
                                                                 GraphicsLayerClient &client) {
    return adoptRef(*new CompositingLayer(type, client, m_compositor));
}

CompositingLayer::CompositingLayer(Type type, GraphicsLayerClient &client,
                                   LayerCompositor &compositor)
    : GraphicsLayer(type, client), m_compositor(compositor) { }

CompositingLayer::~CompositingLayer() {
    willBeDestroyed();
    if (m_compositor.m_presentedVideo == this) m_compositor.invalidatePresentation();
    m_compositor.m_videoLayers.remove(this);
    m_compositor.releaseBacking(*this);
    m_compositor.addDamage(m_drawnBounds);
    m_compositor.changed();
}

void CompositingLayer::noteChange() {
    m_changed = true;
    m_compositor.changed();
    // During a flush (e.g. an invalidation raised while painting), ask for the
    // next one instead; requesting the current flush again asserts.
    if (client().isFlushingLayers()) client().notifySubsequentFlushRequired(this);
    else client().notifyFlushRequired(this);
}

void CompositingLayer::setNeedsDisplay() {
    if (!drawsContent()) return;
    m_dirty = Region(IntRect(IntPoint(), expandedIntSize(size())));
    noteChange();
}

void CompositingLayer::setNeedsDisplayInRect(const FloatRect &rect, ShouldClipToLayer clip) {
    if (!drawsContent()) return;
    auto dirty = enclosingIntRect(rect);
    if (clip == ShouldClipToLayer::Clip)
        dirty.intersect(IntRect(IntPoint(), expandedIntSize(size())));
    if (dirty.isEmpty()) return;
    m_dirty.unite(Region(dirty));
    if (m_dirty.gridSize() > 64) m_dirty = Region(m_dirty.bounds());
    noteChange();
}

bool CompositingLayer::setChildren(Vector<Ref<GraphicsLayer>> &&children) {
    // WebCore re-sets unchanged child lists on every compositing update.
    bool changed = GraphicsLayer::setChildren(WTF::move(children));
    if (changed) noteChange();
    return changed;
}

void CompositingLayer::addChild(Ref<GraphicsLayer> &&child) {
    GraphicsLayer::addChild(WTF::move(child));
    noteChange();
}

void CompositingLayer::addChildAtIndex(Ref<GraphicsLayer> &&child, int index) {
    GraphicsLayer::addChildAtIndex(WTF::move(child), index);
    noteChange();
}

void CompositingLayer::addChildAbove(Ref<GraphicsLayer> &&child, GraphicsLayer *sibling) {
    GraphicsLayer::addChildAbove(WTF::move(child), sibling);
    noteChange();
}

void CompositingLayer::addChildBelow(Ref<GraphicsLayer> &&child, GraphicsLayer *sibling) {
    GraphicsLayer::addChildBelow(WTF::move(child), sibling);
    noteChange();
}

bool CompositingLayer::replaceChild(GraphicsLayer *oldChild, Ref<GraphicsLayer> &&newChild) {
    bool replaced = GraphicsLayer::replaceChild(oldChild, WTF::move(newChild));
    if (replaced) noteChange();
    return replaced;
}

void CompositingLayer::willModifyChildren() { noteChange(); }

void CompositingLayer::setMaskLayer(RefPtr<GraphicsLayer> &&layer) {
    GraphicsLayer::setMaskLayer(WTF::move(layer));
    noteChange();
}

void CompositingLayer::setReplicatedByLayer(RefPtr<GraphicsLayer> &&layer) {
    GraphicsLayer::setReplicatedByLayer(WTF::move(layer));
    noteChange();
}

#define SOS2_LAYER_SETTER(name, type, getter) \
    void CompositingLayer::name(type value) { \
        if (value == getter()) return; \
        GraphicsLayer::name(value); \
        noteChange(); \
    }
SOS2_LAYER_SETTER(setPosition, const FloatPoint &, position)
SOS2_LAYER_SETTER(syncPosition, const FloatPoint &, position)
SOS2_LAYER_SETTER(setAnchorPoint, const FloatPoint3D &, anchorPoint)
SOS2_LAYER_SETTER(setBoundsOrigin, const FloatPoint &, boundsOrigin)
SOS2_LAYER_SETTER(syncBoundsOrigin, const FloatPoint &, boundsOrigin)
SOS2_LAYER_SETTER(setTransform, const TransformationMatrix &, transform)
SOS2_LAYER_SETTER(setChildrenTransform, const TransformationMatrix &, childrenTransform)
SOS2_LAYER_SETTER(setPreserves3D, bool, preserves3D)
SOS2_LAYER_SETTER(setMasksToBounds, bool, masksToBounds)
SOS2_LAYER_SETTER(setContentsVisible, bool, contentsAreVisible)
SOS2_LAYER_SETTER(setBackfaceVisibility, bool, backfaceVisibility)
SOS2_LAYER_SETTER(setOpacity, float, opacity)
SOS2_LAYER_SETTER(setBlendMode, BlendMode, blendMode)
SOS2_LAYER_SETTER(setBackgroundColor, const Color &, backgroundColor)
SOS2_LAYER_SETTER(setContentsRect, const FloatRect &, contentsRect)
SOS2_LAYER_SETTER(setContentsClippingRect, const FloatRoundedRect &, contentsClippingRect)
SOS2_LAYER_SETTER(setContentsRectClipsDescendants, bool, contentsRectClipsDescendants)
#undef SOS2_LAYER_SETTER

void CompositingLayer::setSize(const FloatSize &value) {
    if (value == size()) return;
    GraphicsLayer::setSize(value);
    if (drawsContent()) setNeedsDisplay();
    noteChange();
}

void CompositingLayer::setDrawsContent(bool value) {
    if (value == drawsContent()) return;
    GraphicsLayer::setDrawsContent(value);
    if (value) setNeedsDisplay();
    else {
        m_compositor.releaseBacking(*this);
        m_dirty = Region();
    }
    noteChange();
}

void CompositingLayer::setContentsOpaque(bool value) {
    if (value == contentsOpaque()) return;
    GraphicsLayer::setContentsOpaque(value);
    // The backing's alpha type follows this flag; allocate it again.
    m_compositor.releaseBacking(*this);
    setNeedsDisplay();
    noteChange();
}

void CompositingLayer::setContentsToSolidColor(const Color &color) {
    if (color == m_solidColor) return;
    m_solidColor = color;
    noteChange();
}

void CompositingLayer::setContentsToPlatformLayer(PlatformLayer *, ContentsLayerPurpose purpose) {
    bool video = purpose == ContentsLayerPurpose::Media;
    if (video == m_showsVideo) return;
    m_showsVideo = video;
    m_videoFrame = nullptr;
    if (video) m_compositor.m_videoLayers.add(this);
    else m_compositor.m_videoLayers.remove(this);
    noteChange();
}

// Only RenderLayerBacking gives a layer a video, and a video showing its
// poster paints it instead.
RefPtr<NativeImage> CompositingLayer::currentVideoFrame() const {
    if (!m_showsVideo) return nullptr;
    auto &backing = static_cast<RenderLayerBacking &>(client());
    auto *video = dynamicDowncast<RenderVideo>(backing.owningLayer().renderer());
    if (!video || !video->shouldDisplayVideo()) return nullptr;
    RefPtr player = video->videoElement().player();
    return player ? player->nativeImageForCurrentTime() : nullptr;
}

// The renderer behind a video's frames: SOS2's media engine, the only one,
// made the frame the layer shows.
RefPtr<MediaRendererSOS2> CompositingLayer::videoRenderer() const {
    if (!m_showsVideo || !m_videoFrame) return nullptr;
    auto &backing = static_cast<RenderLayerBacking &>(client());
    auto *video = dynamicDowncast<RenderVideo>(backing.owningLayer().renderer());
    RefPtr player = video ? video->videoElement().player() : nullptr;
    auto *engine =
        player ? dynamicDowncast<MediaPlayerPrivateSOS2>(player->playerPrivate()) : nullptr;
    return engine ? &engine->renderer() : nullptr;
}

void CompositingLayer::flushCompositingState(const FloatRect &visibleRect) {
    // WebCore flushes the root of each frame's tree. Subframe roots are children
    // of the main tree, so updating from the attached root covers every layer.
    if (m_compositor.m_root.get() == this) m_compositor.update(*this, visibleRect);
}

double CompositingLayer::backingStoreMemoryEstimate() const { return m_backing.computeByteSize(); }

LayerCompositor::LayerCompositor(unsigned width, unsigned height, unsigned pixelsWide,
                                 unsigned pixelsTall)
    : m_viewport(width, height), m_pixels(pixelsWide, pixelsTall),
      m_fullCoverPixels(2ull * width * height), m_budget(budgetBytes()) { }

// Only the main thread gives the presentation a renderer: this read needs no
// lock. (The presenter may end it on its own, when a present fails.)
void LayerCompositor::invalidatePresentation() {
    if (!m_presentation.renderer) return;
    std::lock_guard lock(surfaceLock());
    m_presentation.valid = false;
    m_presentation.renderer = nullptr;
    m_presentation.shown = nullptr;
    m_presentedVideo = nullptr;
    m_presentedRect = {};
}

void LayerCompositor::setRoot(GraphicsLayer *root) {
    invalidatePresentation();
    m_root = root;
    m_changed = true;
    m_damage = Region(IntRect(IntPoint(), m_viewport));
    m_budget = budgetBytes();
    m_budgetRetryAt = 0;
}

void LayerCompositor::invalidateAll() {
    invalidatePresentation();
    m_changed = true;
    m_damage = Region(IntRect(IntPoint(), m_viewport));
}

// New video frames come from the player, not from WebCore's layer changes;
// videos outside the tree (a hidden frame's) show none, and a frame of the
// presented video needs no composite: the video presenter puts it in the
// surface, unless it is of another size.
bool LayerCompositor::needsComposite() const {
    if (m_changed) return true;
    std::lock_guard lock(surfaceLock());
    auto &p = m_presentation;
    for (auto *layer : m_videoLayers) {
        if (!layer->m_reached) continue;
        auto frame = layer->currentVideoFrame();
        if (frame == layer->m_videoFrame) continue;
        if (p.valid && (frame == p.shown || (layer == m_presentedVideo && frame &&
                                             frame->size() == p.frameSize)))
            continue;
        return true;
    }
    return false;
}

// A new frame: its contents rectangle is drawn again, unless the video
// presenter already drew it there. The layer keeps the frame it drew, so a
// new one can never reuse its address. Under the lock, the presenter shows no
// newer frame meanwhile, which drawing this one would then cover.
bool LayerCompositor::takeVideoFrame(CompositingLayer &layer) {
    std::lock_guard lock(surfaceLock());
    auto frame = layer.currentVideoFrame();
    if (frame == layer.m_videoFrame) return false;
    bool presented = m_presentation.valid && frame == m_presentation.shown;
    layer.m_videoFrame = WTF::move(frame);
    if (presented) return false;
    addDamage(layer.m_videoBounds, &layer == m_presentedVideo);
    return true;
}

void LayerCompositor::addDamage(const FloatRect &rect, bool presentedFrame) {
    auto damage = intersection(enclosingIntRect(rect), IntRect(IntPoint(), m_viewport));
    if (damage.isEmpty()) return;
    // Only the main thread gives the presentation a renderer and a rectangle.
    if (!presentedFrame && m_presentation.renderer && damage.intersects(m_presentedRect))
        m_presentationStale = true;
    m_damage.unite(Region(damage));
    if (m_damage.gridSize() > 32) m_damage = Region(m_damage.bounds());
}

void LayerCompositor::releaseBacking(CompositingLayer &layer) {
    if (layer.m_backing.isNull()) return;
    m_backingBytes -= layer.m_backing.computeByteSize();
    layer.m_backing.reset();
    layer.m_cover = {};
}

// First the layers' places and covers, then their backings: only once all
// covers fit the budget is any painted.
void LayerCompositor::update(CompositingLayer &root, const FloatRect &viewport) {
    uint64_t now = microseconds();
    bool refine = refinementDue(now);
    if (refine) m_refineAfter = 0;
    if (m_budgetRetryAt && now >= m_budgetRetryAt) {
        m_budget = budgetBytes();
        m_budgetRetryAt = 0;
    }
    m_unsupported = false;
    m_wantedBytes = 0;
    for (auto *layer : m_videoLayers) layer->m_reached = false;
    updateLayer(root, TransformationMatrix(), viewport);
    // Without a feature or the memory to draw the layers, the caller paints
    // them flattened, where they changed: no layer keeps a backing, and what
    // WebCore repaints becomes damage. Switching either way redraws all once.
    bool flatten = m_unsupported || m_wantedBytes > m_budget;
    if (flatten != m_flatten) {
        m_flatten = flatten;
        m_damage = Region(IntRect(IntPoint(), m_viewport));
        m_changed = true;
    }
    updateBackings(root, refine);
}

// Transforms follow WebCore's Skia compositor
// (SkiaCompositingLayer::computeTransformsAndAnimations).
void LayerCompositor::updateLayer(CompositingLayer &layer,
                                  const TransformationMatrix &parentForChildren,
                                  const FloatRect &clip) {
    if (layer.maskLayer() || layer.replicaLayer() || layer.blendMode() != BlendMode::Normal)
        m_unsupported = true;

    auto &size = layer.size();
    auto &anchor = layer.anchorPoint();
    FloatPoint origin(anchor.x() * size.width(), anchor.y() * size.height());
    TransformationMatrix combined = parentForChildren;
    combined.translate3d(origin.x() + layer.position().x() - layer.boundsOrigin().x(),
                         origin.y() + layer.position().y() - layer.boundsOrigin().y(), anchor.z());
    combined.multiply(layer.transform());
    TransformationMatrix forChildren = combined;
    combined.translate3d(-origin.x(), -origin.y(), -anchor.z());
    if (!layer.preserves3D()) forChildren.flatten();
    forChildren.multiply(layer.childrenTransform());
    forChildren.translate3d(-origin.x(), -origin.y(), -anchor.z());
    layer.m_combined = combined;

    FloatRect bounds(FloatPoint(), size);
    // Small layers keep all their pixels while any shows, so movement never
    // repaints them. Larger ones keep only what the viewport shows.
    IntRect cover;
    if (layer.drawsContent() && !intersection(combined.mapRect(bounds), clip).isEmpty()) {
        IntRect whole(IntPoint(), expandedIntSize(size));
        if (uint64_t(whole.width()) * whole.height() <= m_fullCoverPixels) cover = whole;
        else if (auto inverse = combined.inverse())
            cover = intersection(
                enclosingIntRect(inverse->clampedBoundsOfProjectedQuad(FloatQuad(clip))), whole);
    }
    layer.m_wantedCover = cover;
    if (cover.width() > 0 && cover.height() > 0) {
        auto pixels = gridPixels(cover);
        uint64_t layerBytes = uint64_t(pixels.width()) * uint64_t(pixels.height()) * 4;
        m_wantedBytes = layerBytes > std::numeric_limits<uint64_t>::max() - m_wantedBytes
                            ? std::numeric_limits<uint64_t>::max()
                            : m_wantedBytes + layerBytes;
    }
    if (layer.m_showsVideo) {
        layer.m_reached = true;
        layer.m_videoBounds = intersection(combined.mapRect(layer.contentsRect()), clip);
        if (takeVideoFrame(layer)) m_changed = true;
    }

    FloatRect childClip = clip;
    if (layer.masksToBounds() && !layer.preserves3D()) {
        TransformationMatrix clipTransform = combined;
        clipTransform.translate(layer.boundsOrigin().x(), layer.boundsOrigin().y());
        childClip.intersect(clipTransform.mapRect(bounds));
    }
    layer.m_subtreeBounds = intersection(combined.mapRect(bounds), clip);
    for (auto &child : layer.children()) {
        auto &childLayer = static_cast<CompositingLayer &>(child.get());
        updateLayer(childLayer, forChildren, childClip);
        layer.m_subtreeBounds.unite(childLayer.m_subtreeBounds);
    }
    // A change can move, reveal or hide anything in the subtree: redraw where
    // it was and where it is now.
    if (layer.m_changed) {
        addDamage(layer.m_drawnBounds);
        addDamage(layer.m_subtreeBounds);
        layer.m_changed = false;
    }
    layer.m_drawnBounds = layer.m_subtreeBounds;
}

void LayerCompositor::updateBackings(CompositingLayer &layer, bool refine) {
    IntRect cover = m_flatten ? IntRect() : layer.m_wantedCover;
    if (cover.isEmpty()) {
        releaseBacking(layer);
        // Flattened, what WebCore repainted is the caller's to paint. A layer
        // out of view paints whole once it shows again.
        if (m_flatten)
            for (auto &rect : layer.m_dirty.rects())
                addDamage(layer.m_combined.mapRect(FloatRect(rect)));
        layer.m_dirty = Region();
    } else if ((cover == layer.m_cover && !layer.m_backing.isNull()) || moveCover(layer, cover)) {
        if (refine && layer.m_coverMoved) {
            layer.m_dirty = Region(layer.m_cover);
            layer.m_coverMoved = false;
        }
        paintDirty(layer);
    }
    for (auto &child : layer.children())
        updateBackings(static_cast<CompositingLayer &>(child.get()), refine);
}

// Covers move in CSS pixels, their bitmaps in whole pixels of the layer's own
// grid: the pixels both covers touch keep what they show.
bool LayerCompositor::moveCover(CompositingLayer &layer, const IntRect &cover) {
    IntRect old = layer.m_backing.isNull() ? IntRect() : layer.m_cover;
    IntRect kept = intersection(old, cover);
    IntRect oldPixels = gridPixels(old);
    IntRect pixels = gridPixels(cover);
    IntRect keptPixels = intersection(oldPixels, pixels);
    if (!layer.m_backing.isNull() && oldPixels.size() == pixels.size()) {
        // Scrolling: keep the bitmap and shift the pixels that stay in view.
        if (!keptPixels.isEmpty()) {
            IntSize delta = oldPixels.location() - pixels.location();
            scrollPixels(static_cast<uint32_t *>(layer.m_backing.getPixels()), pixels.width(),
                         pixels.width(), pixels.height(),
                         {0, 0, unsigned(pixels.width()), unsigned(pixels.height())},
                         delta.width(), delta.height());
        }
    } else {
        uint64_t bytes = uint64_t(pixels.width()) * pixels.height() * 4;
        SkBitmap backing;
        auto info =
            SkImageInfo::Make(pixels.width(), pixels.height(), kBGRA_8888_SkColorType,
                              layer.contentsOpaque() ? kOpaque_SkAlphaType : kPremul_SkAlphaType);
        if (!backing.tryAllocPixels(info)) {
            // The page has no more memory: what it holds becomes its budget
            // until it may have freed some, and the caller paints the layers
            // flattened meanwhile.
            releaseBacking(layer);
            m_budget = std::min(m_budget, m_backingBytes);
            m_budgetRetryAt = microseconds() + budgetRetryUs;
            m_flatten = true;
            m_damage = Region(IntRect(IntPoint(), m_viewport));
            m_changed = true;
            return false;
        }
        if (!keptPixels.isEmpty())
            layer.m_backing.readPixels(
                backing.info().makeWH(keptPixels.width(), keptPixels.height()),
                backing.getAddr(keptPixels.x() - pixels.x(), keptPixels.y() - pixels.y()),
                backing.rowBytes(), keptPixels.x() - oldPixels.x(), keptPixels.y() - oldPixels.y());
        releaseBacking(layer);
        layer.m_backing = WTF::move(backing);
        m_backingBytes += bytes;
    }
    layer.m_cover = cover;
    Region exposed(cover);
    exposed.subtract(Region(kept));
    if (!old.isEmpty() && !kept.isEmpty() && !exposed.isEmpty()) {
        layer.m_coverMoved = true;
        m_refineAfter = microseconds() + refineDelayUs;
    }
    layer.m_dirty.unite(exposed);
    return true;
}

void LayerCompositor::paintDirty(CompositingLayer &layer) {
    Region dirty = layer.m_dirty;
    dirty.intersect(Region(layer.m_cover));
    layer.m_dirty = Region();
    if (dirty.isEmpty()) return;
    // As in the direct path: paint sparse damage rect by rect, dense damage at once.
    auto rects = dirty.rects();
    auto extent = dirty.bounds();
    if (coalesceDamage(rects.size(), dirty.totalArea(), extent.size().unclampedArea()))
        rects = {extent};
    // WebKit's text contrast and gamma, as on the page surface.
    auto props = FontRenderOptions::singleton().createSurfaceProps();
    auto canvas = SkCanvas::MakeRasterDirect(layer.m_backing.info(), layer.m_backing.getPixels(),
                                             layer.m_backing.rowBytes(), &props);
    if (!canvas) return;
    // Every pixel a rectangle touches is painted, edge pixels it shares with
    // its neighbours too: the bitmap's own edges show.
    float s = deviceScale();
    auto backingRect = gridPixels(layer.m_cover);
    for (auto &rect : rects) {
        auto pixels = gridPixels(rect);
        auto area = gridArea(pixels);
        canvas->save();
        canvas->translate(-backingRect.x(), -backingRect.y());
        canvas->clipIRect(pixels);
        canvas->scale(s, s);
        if (!layer.contentsOpaque()) canvas->clear(SK_ColorTRANSPARENT);
        {
            GraphicsContextSkia context(*canvas, RenderingMode::Unaccelerated,
                                        RenderingPurpose::LayerBacking);
            layer.paintGraphicsLayerContents(context, area);
        }
        canvas->restore();
        addDamage(layer.m_combined.mapRect(FloatRect(area)));
    }
    m_changed = true;
}

Composition LayerCompositor::composite(SkCanvas &canvas) {
    // Frames that came without a rendering update.
    for (auto *layer : m_videoLayers)
        if (layer->m_reached) takeVideoFrame(*layer);
    m_changed = false;
    Composition composition{std::exchange(m_damage, Region()), m_flatten || !m_root};
    auto &damage = composition.damage;
    if (damage.isEmpty()) {
        updatePresentation();
        return composition;
    }
    // Sparse damage goes rectangle by rectangle, dense damage as its bounds.
    auto rects = damage.rects();
    auto extent = damage.bounds();
    if (coalesceDamage(rects.size(), damage.totalArea(), extent.size().unclampedArea())) {
        damage = Region(extent);
        rects = {extent};
    }
    if (composition.flatten) {
        invalidatePresentation();
        return composition;
    }
    // Draw only the damage: the rest of the surface already shows these layers.
    auto &root = static_cast<CompositingLayer &>(*m_root);
    for (auto &rect : rects) {
        canvas.save();
        canvas.resetMatrix();
        auto pixels = deviceRect(rect, m_pixels.width(), m_pixels.height());
        canvas.clipIRect(pixels);
        // Under a layer that hides the whole rectangle (a playing video),
        // nothing is drawn, not even the white.
        Vector<CompositingLayer *> path;
        m_occluder.clear();
        findOccluder(root, rect, path);
        m_occluded = !m_occluder.isEmpty();
        if (!m_occluded) canvas.clear(SK_ColorWHITE);
        drawLayer(canvas, root, rect);
        canvas.restore();
        m_occluded = false;
    }
    updatePresentation();
    return composition;
}

// After a composite. Unless it drew more than the video's frames into the
// presented rectangle, the overlay holds, as long as frames keep their size.
void LayerCompositor::updatePresentation() {
    std::lock_guard lock(surfaceLock());
    auto &p = m_presentation;
    auto *video = m_presentedVideo;
    auto image = video && video->m_videoFrame ? video->m_videoFrame->platformImage() : nullptr;
    if (p.valid && !m_presentationStale && video->m_reached && image &&
        IntSize(image->width(), image->height()) == p.frameSize &&
        video->videoRenderer() == p.renderer)
        p.shown = video->m_videoFrame;
    else preparePresentation();
    m_presentationStale = false;
}

// The topmost layer that draws all of `damage` opaquely, with no group
// opacity, 3D or clip short of the damage above it. Its path from the root
// goes to m_occluder.
void LayerCompositor::findOccluder(CompositingLayer &layer, const IntRect &damage,
                                   Vector<CompositingLayer *> &path) {
    // drawLayer skips at least what this skips, so it reaches the occluder.
    bool contentsVisible = layer.contentsAreVisible();
    if ((!contentsVisible && layer.children().isEmpty()) ||
        layer.renderingIsSuppressedIncludingDescendants() || layer.opacity() < 1 ||
        layer.preserves3D() || !layer.m_subtreeBounds.intersects(damage))
        return;
    path.append(&layer);
    if (contentsVisible && coversOpaquely(layer, damage)) m_occluder = path;
    // As drawLayer clips the children.
    auto clipping = layer.contentsClippingRect();
    bool clipsToContents =
        layer.contentsRectClipsDescendants() && clipsContents(clipping, layer.contentsRect());
    bool clipped = false;
    if (clipsToContents || layer.masksToBounds()) {
        auto clipTransform = childClipTransform(layer, clipsToContents);
        FloatRect clip =
            clipsToContents ? clipping.rect() : FloatRect(FloatPoint(), layer.size());
        clipped = (clipsToContents && clipping.hasNonZeroRadii()) ||
                  !translatesOnly(clipTransform) ||
                  !pixelRect(clipTransform, clip).contains(gridPixels(damage));
    }
    if (!clipped)
        for (auto &child : layer.children())
            findOccluder(static_cast<CompositingLayer &>(child.get()), damage, path);
    path.removeLast();
}

// Whether every surface pixel `damage` touches (gridPixels) is drawn opaquely
// by the layer, as the composite draws it: a playing video's frame
// (pixelRect), or a backing of opaque pixels (gridPixels of its cover).
bool LayerCompositor::coversOpaquely(const CompositingLayer &layer, const IntRect &damage) const {
    auto &matrix = layer.m_combined;
    if (!translatesOnly(matrix)) return false;
    auto pixels = gridPixels(damage);
    auto image = layer.m_videoFrame ? layer.m_videoFrame->platformImage() : nullptr;
    auto clipping = layer.contentsClippingRect();
    if (image && image->isOpaque() && !clipping.hasNonZeroRadii() &&
        pixelRect(matrix, intersection(layer.contentsRect(), clipping.rect())).contains(pixels))
        return true;
    if (!layer.contentsOpaque() || layer.m_backing.isNull()) return false;
    auto backing = gridPixels(layer.m_cover);
    backing.move(deviceOffset(matrix));
    return backing.contains(pixels);
}

// Layers that are only translated draw at whole pixels: exact copies, and text
// stays sharp while it slides. Other transforms are filtered. The matrix maps
// the layer's CSS pixels to the surface's.
static SkM44 drawingMatrix(const TransformationMatrix &matrix, bool &exact) {
    exact = translatesOnly(matrix);
    float s = deviceScale();
    if (!exact) return SkM44::Scale(s, s) * SkM44(matrix);
    auto offset = deviceOffset(matrix);
    return SkM44::Translate(offset.width(), offset.height()) * SkM44::Scale(s, s);
}

// As drawingMatrix, for a bitmap of the layer's own grid (gridPixels of its
// cover).
static SkM44 gridMatrix(const TransformationMatrix &matrix) {
    float s = deviceScale();
    if (!translatesOnly(matrix))
        return SkM44::Scale(s, s) * SkM44(matrix) * SkM44::Scale(1 / s, 1 / s);
    auto offset = deviceOffset(matrix);
    return SkM44::Translate(offset.width(), offset.height());
}

// A video frame converted at the size the page shows it (MediaRendererSOS2::
// frameSize), in the surface's pixels, rounded: a pixel off a side at most
// where pixelRect rounds the video's edges the other way.
static bool fits(const IntRect &pixels, const SkImage &image) {
    return std::abs(pixels.width() - image.width()) <= 1 &&
           std::abs(pixels.height() - image.height()) <= 1;
}

// Paint order and clipping follow SkiaCompositingLayer::recursivePaint. The
// canvas matrix is identity between layers; 3D transforms are drawn flattened.
void LayerCompositor::drawLayer(SkCanvas &canvas, CompositingLayer &layer, const IntRect &damage) {
    // Hidden contents (visibility: hidden) still draw their children, which
    // may be visible (SkiaCompositingLayer::isVisible). Subtrees away from
    // the damage draw nothing there.
    bool contentsVisible = layer.contentsAreVisible();
    if ((!contentsVisible && layer.children().isEmpty()) ||
        layer.renderingIsSuppressedIncludingDescendants() || layer.opacity() <= 0 ||
        !layer.m_subtreeBounds.intersects(damage))
        return;
    // Before the occluder, only its path is walked, for the clips.
    if (m_occluded) {
        if (!m_occluder.contains(&layer)) return;
        if (&layer == m_occluder.last()) m_occluded = false;
        else contentsVisible = false;
    }
    float alpha = layer.opacity();
    bool group = alpha < 1 && !layer.children().isEmpty();
    int saved = canvas.getSaveCount();
    if (group) {
        SkRect bounds = toPixels(layer.m_subtreeBounds);
        canvas.saveLayerAlphaf(&bounds, alpha);
    }
    if (contentsVisible && (layer.backfaceVisibility() || !layer.m_combined.isBackFaceVisible()))
        drawContents(canvas, layer, group ? 1 : alpha);
    if (!layer.children().isEmpty()) {
        auto clipping = layer.contentsClippingRect();
        bool clipsToContents = !layer.preserves3D() && layer.contentsRectClipsDescendants() &&
                               clipsContents(clipping, layer.contentsRect());
        bool masks = !layer.preserves3D() && layer.masksToBounds();
        if (clipsToContents || masks) {
            canvas.save();
            bool exact;
            canvas.setMatrix(drawingMatrix(childClipTransform(layer, clipsToContents), exact));
            bool antialias = !exact;
            if (clipsToContents) canvas.clipRRect(SkRRect(clipping), antialias);
            else canvas.clipRect(SkRect(FloatRect(FloatPoint(), layer.size())), antialias);
            canvas.resetMatrix();
        }
        for (auto &child : layer.children())
            drawLayer(canvas, static_cast<CompositingLayer &>(child.get()), damage);
    }
    canvas.restoreToCount(saved);
}

void LayerCompositor::drawContents(SkCanvas &canvas, CompositingLayer &layer, float alpha) {
    bool integer;
    canvas.save();
    canvas.setMatrix(drawingMatrix(layer.m_combined, integer));
    SkPaint paint;
    paint.setAntiAlias(!integer);
    if (layer.backgroundColor().isVisible()) {
        paint.setColor(SkColor(layer.backgroundColor().colorWithAlphaMultipliedBy(alpha)));
        canvas.drawRect(SkRect(FloatRect(FloatPoint(), layer.size())), paint);
    }
    if (!layer.m_backing.isNull()) {
        SkPaint imagePaint;
        imagePaint.setAlphaf(alpha);
        imagePaint.setAntiAlias(!integer);
        auto image = SkImages::RasterFromPixmap(layer.m_backing.pixmap(), nullptr, nullptr);
        SkSamplingOptions sampling =
            integer ? SkSamplingOptions() : SkSamplingOptions(SkFilterMode::kLinear);
        auto backingRect = gridPixels(layer.m_cover);
        canvas.save();
        canvas.setMatrix(gridMatrix(layer.m_combined));
        canvas.drawImage(image, backingRect.x(), backingRect.y(), sampling, &imagePaint);
        canvas.restore();
    }
    bool solidColor = layer.m_solidColor.isValid() && layer.m_solidColor.isVisible();
    if (!solidColor && !layer.m_videoFrame) {
        canvas.restore();
        return;
    }
    auto clipping = layer.contentsClippingRect();
    if (clipsContents(clipping, layer.contentsRect()))
        canvas.clipRRect(SkRRect(clipping), !integer);
    if (solidColor) {
        paint.setColor(SkColor(layer.m_solidColor.colorWithAlphaMultipliedBy(alpha)));
        canvas.drawRect(SkRect(layer.contentsRect()), paint);
    }
    if (auto image = layer.m_videoFrame ? layer.m_videoFrame->platformImage() : nullptr) {
        // Frames come at the size the page shows them (MediaRendererSOS2::
        // frameSize): at whole pixels they are copied, never filtered.
        SkPaint imagePaint;
        imagePaint.setAlphaf(alpha);
        auto contents = layer.contentsRect();
        auto pixels = pixelRect(layer.m_combined, contents);
        if (integer && fits(pixels, *image)) {
            // Clips stay where they were set; only the matrix goes.
            canvas.resetMatrix();
            drawFrame(canvas, image, pixels, imagePaint);
        } else
            canvas.drawImageRect(image, SkRect::Make(image->bounds()), SkRect(contents),
                                 SkSamplingOptions(SkFilterMode::kLinear), &imagePaint,
                                 SkCanvas::kFast_SrcRectConstraint);
    }
    canvas.restore();
}

// The playing video the presenter may take over, when the surface shows it as
// the presenter would draw it: one video, its frames opaque and unscaled,
// under no transform but translations, which the composite rounds to the
// surface's pixels as pixelRect does its clips (at any CSS offset: a page at a
// fractional scale puts most at fractions), and no group opacity; rounded
// clips only where their corners stay outside. The layers drawn above it
// within its rectangle go to the overlay. Under surfaceLock(), after a
// composite.
void LayerCompositor::preparePresentation() {
    auto &p = m_presentation;
    std::lock_guard lock(surfaceLock());
    p.valid = false;
    p.renderer = nullptr;
    p.shown = nullptr;
    p.overlaid = false;
    m_presentedVideo = nullptr;
    if (m_flatten || !m_root) return;
    CompositingLayer *video = nullptr;
    for (auto *layer : m_videoLayers) {
        if (!layer->m_reached || !layer->m_videoFrame) continue;
        if (video) return;
        video = layer;
    }
    if (!video) return;
    auto &layer = *video;
    auto image = layer.m_videoFrame->platformImage();
    auto contents = layer.contentsRect();
    if (!image || !image->isOpaque() || !layer.contentsAreVisible() || layer.opacity() < 1 ||
        layer.renderingIsSuppressedIncludingDescendants())
        return;
    auto frame = pixelRect(layer.m_combined, contents);
    if (!fits(frame, *image)) return;
    // Where drawLayer and drawContents leave the frame, clip by clip, in CSS
    // pixels and in the surface's as the clips round.
    FloatRect shown{FloatPoint(), FloatSize(m_viewport)};
    IntRect pixels{IntPoint(), m_pixels};
    auto clipTo = [&](const FloatRoundedRect &clip, const TransformationMatrix &matrix) {
        if (!translatesOnly(matrix)) return false;
        FloatSize offset(matrix.m41(), matrix.m42());
        auto local = shown;
        local.move(-offset);
        if (clip.hasNonZeroRadii() && !clip.intersectionIsRectangular(local)) return false;
        auto rect = clip.rect();
        rect.move(offset);
        shown.intersect(rect);
        pixels.intersect(pixelRect(matrix, clip.rect()));
        return true;
    };
    if (!clipTo(FloatRoundedRect(contents), layer.m_combined)) return;
    auto clipping = layer.contentsClippingRect();
    if (clipsContents(clipping, contents) && !clipTo(clipping, layer.m_combined)) return;
    for (auto *at = layer.parent(); at; at = at->parent()) {
        auto &ancestor = static_cast<const CompositingLayer &>(*at);
        if (ancestor.opacity() < 1 || ancestor.renderingIsSuppressedIncludingDescendants())
            return;
        // As in drawLayer, which draws 3D flattened in tree order, an
        // ancestor that keeps 3D clips nothing. WebKit's structural layers
        // all keep 3D, a fixed element's viewport anchor among them.
        if (ancestor.preserves3D()) continue;
        auto clip = ancestor.contentsClippingRect();
        if (ancestor.contentsRectClipsDescendants() &&
            clipsContents(clip, ancestor.contentsRect())) {
            if (!clipTo(clip, ancestor.m_combined)) return;
        } else if (ancestor.masksToBounds()) {
            auto matrix = ancestor.m_combined;
            matrix.translate(ancestor.boundsOrigin().x(), ancestor.boundsOrigin().y());
            if (!clipTo(FloatRoundedRect(FloatRect(FloatPoint(), ancestor.size())), matrix)) return;
        }
    }
    // In CSS pixels, all that shows of it, for the layers above and damage.
    IntRect rect = enclosingIntRect(shown);
    if (rect.isEmpty() || pixels.isEmpty()) return;
    if (m_overlay.isNull() &&
        !m_overlay.tryAllocPixels(SkImageInfo::Make(m_pixels.width(), m_pixels.height(),
                                                    kBGRA_8888_SkColorType, kPremul_SkAlphaType)))
        return;
    auto area = SkIRect::MakeXYWH(pixels.x(), pixels.y(), pixels.width(), pixels.height());
    m_overlay.erase(SK_ColorTRANSPARENT, area);
    auto canvas =
        SkCanvas::MakeRasterDirect(m_overlay.info(), m_overlay.getPixels(), m_overlay.rowBytes());
    if (!canvas) return;
    canvas->clipIRect(area);
    bool above = false, drew = false;
    drawAbove(*canvas, static_cast<CompositingLayer &>(*m_root), rect, layer, above, drew);
    p.renderer = layer.videoRenderer();
    if (!p.renderer) return;
    p.rect = pixels;
    p.frameRect = frame;
    p.frameSize = IntSize(image->width(), image->height());
    m_presentedRect = rect;
    p.overlaid = drew;
    p.shown = layer.m_videoFrame;
    p.valid = true;
    m_presentedVideo = &layer;
    presentationsMade.fetch_add(1, std::memory_order_release);
    presentationsMade.notify_all();
}

// As drawLayer, but only what comes after the video's own contents: its
// children and the layers painted after it.
void LayerCompositor::drawAbove(SkCanvas &canvas, CompositingLayer &layer, const IntRect &rect,
                                const CompositingLayer &video, bool &above, bool &drew) {
    bool contentsVisible = layer.contentsAreVisible();
    if ((!contentsVisible && layer.children().isEmpty()) ||
        layer.renderingIsSuppressedIncludingDescendants() || layer.opacity() <= 0 ||
        !layer.m_subtreeBounds.intersects(rect))
        return;
    float alpha = layer.opacity();
    bool group = above && alpha < 1 && !layer.children().isEmpty();
    int saved = canvas.getSaveCount();
    if (group) {
        SkRect bounds = toPixels(layer.m_subtreeBounds);
        canvas.saveLayerAlphaf(&bounds, alpha);
    }
    if (&layer == &video) above = true;
    else if (above && contentsVisible &&
             (layer.backfaceVisibility() || !layer.m_combined.isBackFaceVisible())) {
        drawContents(canvas, layer, group ? 1 : alpha);
        drew = true;
    }
    if (!layer.children().isEmpty()) {
        auto clipping = layer.contentsClippingRect();
        bool clipsToContents = !layer.preserves3D() && layer.contentsRectClipsDescendants() &&
                               clipsContents(clipping, layer.contentsRect());
        bool masks = !layer.preserves3D() && layer.masksToBounds();
        if (clipsToContents || masks) {
            canvas.save();
            bool exact;
            canvas.setMatrix(drawingMatrix(childClipTransform(layer, clipsToContents), exact));
            if (clipsToContents) canvas.clipRRect(SkRRect(clipping), !exact);
            else canvas.clipRect(SkRect(FloatRect(FloatPoint(), layer.size())), !exact);
            canvas.resetMatrix();
        }
        for (auto &child : layer.children())
            drawAbove(canvas, static_cast<CompositingLayer &>(child.get()), rect, video, above,
                      drew);
    }
    canvas.restoreToCount(saved);
}

}
