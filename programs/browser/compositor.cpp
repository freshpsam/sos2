#include "config.h"
#include "compositor.h"

#include "pixels.h"
#include "scale.h"
#include "MediaPlayerPrivateSOS2.h"
#include <WebCore/FloatQuad.h>
#include <WebCore/FontRenderOptions.h>
#include <WebCore/GraphicsContextSkia.h>
#include <WebCore/GraphicsLayerClient.h>
#include <WebCore/HTMLVideoElement.h>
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
constexpr Seconds budgetRetry = 5_s;

// Whether a layer's contents clip cuts anything from its contents: rounded
// corners, or a rectangle smaller than they are.
bool clipsContents(const FloatRoundedRect &clip, const FloatRect &contents) {
    return clip.hasNonZeroRadii() || !clip.rect().contains(contents);
}

// The budget holds the same CSS area at any scale.
uint64_t budgetBytes() {
    return uint64_t(double(backingBudgetBytes) * deviceScale * deviceScale);
}

SkRect toPixels(const FloatRect &css) {
    float s = deviceScale;
    return SkRect::MakeXYWH(css.x() * s, css.y() * s, css.width() * s, css.height() * s);
}

// Whether a layer's matrix only translates it: the composite then draws it at
// whole pixels (drawingMatrix).
bool translatesOnly(const TransformationMatrix &matrix) {
    return matrix.isIdentityOrTranslation() && !matrix.m43();
}

// The whole pixels of the surface's that such a matrix moves a layer by.
IntSize deviceOffset(const TransformationMatrix &matrix) {
    float s = deviceScale;
    return {int(std::round(s * matrix.m41())), int(std::round(s * matrix.m42()))};
}

// Under a translation, the surface's pixels a rectangle of the layer's
// covers: its edges rounded as a clip's are.
IntRect pixelRect(const TransformationMatrix &matrix, const FloatRect &rect) {
    float s = deviceScale;
    auto offset = deviceOffset(matrix);
    int x0 = offset.width() + clipEdge(s * rect.x()), y0 = offset.height() + clipEdge(s * rect.y());
    int x1 = offset.width() + clipEdge(s * rect.maxX()),
        y1 = offset.height() + clipEdge(s * rect.maxY());
    return {x0, y0, x1 - x0, y1 - y0};
}
}

// 3D is drawn flattened in tree order: a layer that keeps it clips nothing.
// WebKit's structural layers all do, a fixed element's viewport anchor among
// them.
std::optional<CompositingLayer::ChildClip> CompositingLayer::childClip() const {
    if (preserves3D()) return std::nullopt;
    auto clipping = contentsClippingRect();
    if (contentsRectClipsDescendants() && clipsContents(clipping, contentsRect()))
        return ChildClip{clipping, m_combined};
    if (!masksToBounds()) return std::nullopt;
    auto matrix = m_combined;
    matrix.translate(boundsOrigin().x(), boundsOrigin().y());
    return ChildClip{FloatRoundedRect(FloatRect(FloatPoint(), size())), matrix};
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

void CompositingLayer::addChild(Ref<GraphicsLayer> &&child) {
    GraphicsLayer::addChild(WTF::move(child));
    noteChange();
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
RefPtr<MediaPlayer> CompositingLayer::videoPlayer() const {
    if (!m_showsVideo) return nullptr;
    auto &backing = static_cast<RenderLayerBacking &>(client());
    auto *video = dynamicDowncast<RenderVideo>(backing.owningLayer().renderer());
    return video && video->shouldDisplayVideo() ? video->videoElement().player() : nullptr;
}

RefPtr<NativeImage> CompositingLayer::currentVideoFrame() const {
    RefPtr player = videoPlayer();
    return player ? player->nativeImageForCurrentTime() : nullptr;
}

// The renderer behind a video's frames: SOS2's media engine, the only one,
// made the frame the layer shows.
RefPtr<MediaRendererSOS2> CompositingLayer::videoRenderer() const {
    RefPtr player = videoPlayer();
    auto *engine =
        player ? dynamicDowncast<MediaPlayerPrivateSOS2>(player->playerPrivate()) : nullptr;
    return engine ? &engine->renderer() : nullptr;
}

void CompositingLayer::flushCompositingState(const FloatRect &visibleRect) {
    // WebCore flushes the root of each frame's tree. Subframe roots are children
    // of the main tree, so updating from the attached root covers every layer.
    if (m_compositor.m_root.get() == this) m_compositor.update(*this, visibleRect);
}

LayerCompositor::LayerCompositor() : m_budget(budgetBytes()) { }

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
    invalidateAll();
    m_root = root;
    m_budget = budgetBytes();
    m_budgetRetryAt = {};
}

void LayerCompositor::invalidateAll() {
    invalidatePresentation();
    redrawAll();
}

void LayerCompositor::redrawAll() {
    m_changed = true;
    m_damage = Region(viewRect);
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
    auto damage = intersection(enclosingIntRect(rect), viewRect);
    if (damage.isEmpty()) return;
    // Only the main thread gives the presentation a renderer and a rectangle.
    if (!presentedFrame && m_presentation.renderer && damage.intersects(m_presentedRect))
        m_presentationStale = true;
    m_damage.unite(Region(damage));
    if (m_damage.gridSize() > 32) m_damage = Region(m_damage.bounds());
}

void LayerCompositor::releasePlaced(CompositingLayer &layer) {
    layer.m_placed.seen = false;
    if (layer.m_placed.pixels.isNull()) return;
    m_placedBytes -= layer.m_placed.pixels.computeByteSize();
    layer.m_placed.pixels.reset();
}

void LayerCompositor::releaseBacking(CompositingLayer &layer) {
    releasePlaced(layer);
    if (layer.m_backing.isNull()) return;
    m_backingBytes -= layer.m_backing.computeByteSize();
    layer.m_backing.reset();
    layer.m_cover = {};
}

// First the layers' places and covers, then their backings: only once all
// covers fit the budget is any painted.
void LayerCompositor::update(CompositingLayer &root, const FloatRect &viewport) {
    auto now = MonotonicTime::now();
    bool refine = refinementDue(now);
    if (refine) m_refineAfter = {};
    if (m_budgetRetryAt && now >= m_budgetRetryAt) {
        m_budget = budgetBytes();
        m_budgetRetryAt = {};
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
        redrawAll();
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
        if (whole.size().unclampedArea() <= 2 * viewRect.size().unclampedArea()) cover = whole;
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
            scrollPixels(static_cast<uint32_t *>(layer.m_backing.getPixels()), pixels.size(),
                         delta);
        }
    } else {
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
            m_budgetRetryAt = MonotonicTime::now() + budgetRetry;
            m_flatten = true;
            redrawAll();
            return false;
        }
        if (!keptPixels.isEmpty())
            layer.m_backing.readPixels(
                backing.info().makeWH(keptPixels.width(), keptPixels.height()),
                backing.getAddr(keptPixels.x() - pixels.x(), keptPixels.y() - pixels.y()),
                backing.rowBytes(), keptPixels.x() - oldPixels.x(), keptPixels.y() - oldPixels.y());
        releaseBacking(layer);
        layer.m_backing = WTF::move(backing);
        m_backingBytes += layer.m_backing.computeByteSize();
    }
    layer.m_cover = cover;
    ++layer.m_painted;
    Region exposed(cover);
    exposed.subtract(Region(kept));
    if (!old.isEmpty() && !kept.isEmpty() && !exposed.isEmpty()) {
        layer.m_coverMoved = true;
        m_refineAfter = MonotonicTime::now() + refineDelay;
    }
    layer.m_dirty.unite(exposed);
    return true;
}

void LayerCompositor::paintDirty(CompositingLayer &layer) {
    Region dirty = layer.m_dirty;
    dirty.intersect(Region(layer.m_cover));
    layer.m_dirty = Region();
    if (dirty.isEmpty()) return;
    ++layer.m_painted;
    // As in the direct path: paint sparse damage rect by rect, dense damage at once.
    coalesce(dirty);
    // WebKit's text contrast and gamma, as on the page surface.
    auto props = FontRenderOptions::singleton().createSurfaceProps();
    auto canvas = SkCanvas::MakeRasterDirect(layer.m_backing.info(), layer.m_backing.getPixels(),
                                             layer.m_backing.rowBytes(), &props);
    if (!canvas) return;
    // Every pixel a rectangle touches is painted, edge pixels it shares with
    // its neighbours too: the bitmap's own edges show.
    float s = deviceScale;
    auto backingRect = gridPixels(layer.m_cover);
    for (auto &rect : dirty.rects()) {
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
    m_composites++; // see placed()
    Composition composition{std::exchange(m_damage, Region()), m_flatten || !m_root};
    auto &damage = composition.damage;
    if (damage.isEmpty()) {
        updatePresentation();
        return composition;
    }
    // Sparse damage goes rectangle by rectangle, dense damage as its bounds.
    coalesce(damage);
    if (composition.flatten) {
        invalidatePresentation();
        return composition;
    }
    // Draw only the damage: the rest of the surface already shows these layers.
    auto &root = static_cast<CompositingLayer &>(*m_root);
    for (auto &rect : damage.rects()) {
        canvas.save();
        canvas.resetMatrix();
        auto pixels = toViewPixels(rect);
        canvas.clipIRect(pixels);
        // Under a layer that hides the whole rectangle (a playing video),
        // nothing is drawn, not even the white.
        Vector<CompositingLayer *> path;
        m_start.clear();
        findOccluder(root, rect, path);
        if (m_start.isEmpty()) canvas.clear(SK_ColorWHITE);
        drawLayer(canvas, root, rect);
        canvas.restore();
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
// goes to m_start.
void LayerCompositor::findOccluder(CompositingLayer &layer, const IntRect &damage,
                                   Vector<CompositingLayer *> &path) {
    // drawLayer skips at least what this skips, so it reaches the occluder.
    bool contentsVisible = layer.contentsAreVisible();
    if ((!contentsVisible && layer.children().isEmpty()) ||
        layer.renderingIsSuppressedIncludingDescendants() || layer.opacity() < 1 ||
        layer.preserves3D() || !layer.m_subtreeBounds.intersects(damage))
        return;
    path.append(&layer);
    if (contentsVisible && coversOpaquely(layer, damage)) m_start = path;
    auto clip = layer.childClip();
    if (!clip || (!clip->rect.hasNonZeroRadii() && translatesOnly(clip->matrix) &&
                  pixelRect(clip->matrix, clip->rect.rect()).contains(gridPixels(damage))))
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
    float s = deviceScale;
    if (!exact) return SkM44::Scale(s, s) * SkM44(matrix);
    auto offset = deviceOffset(matrix);
    return SkM44::Translate(offset.width(), offset.height()) * SkM44::Scale(s, s);
}

// As drawingMatrix, for a bitmap of the layer's own grid (gridPixels of its
// cover).
static SkM44 gridMatrix(const TransformationMatrix &matrix) {
    float s = deviceScale;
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
    // Before the layer it starts from, only the path there is walked, for the
    // clips.
    if (!m_start.isEmpty()) {
        if (!m_start.contains(&layer)) return;
        bool reached = &layer == m_start.last();
        if (!reached || m_above) contentsVisible = false;
        if (reached) m_start.clear();
    }
    float alpha = layer.opacity();
    bool group = alpha < 1 && !layer.children().isEmpty();
    int saved = canvas.getSaveCount();
    if (group) {
        SkRect bounds = toPixels(layer.m_subtreeBounds);
        canvas.saveLayerAlphaf(&bounds, alpha);
    }
    if (contentsVisible && (layer.backfaceVisibility() || !layer.m_combined.isBackFaceVisible())) {
        drawContents(canvas, layer, group ? 1 : alpha);
        m_drew = true;
    }
    if (auto clip = layer.childClip()) {
        canvas.save();
        bool exact;
        canvas.setMatrix(drawingMatrix(clip->matrix, exact));
        canvas.clipRRect(SkRRect(clip->rect), !exact);
        canvas.resetMatrix();
    }
    for (auto &child : layer.children())
        drawLayer(canvas, static_cast<CompositingLayer &>(child.get()), damage);
    canvas.restoreToCount(saved);
}

const SkBitmap *LayerCompositor::placed(CompositingLayer &layer) {
    auto &placed = layer.m_placed;
    // A cover that moved has painted (moveCover), or lost its backing.
    bool same = placed.seen && placed.painted == layer.m_painted &&
                placed.matrix == layer.m_combined;
    if (same && !placed.pixels.isNull()) return &placed.pixels;
    if (!same) {
        releasePlaced(layer);
        placed.seen = true;
        placed.painted = layer.m_painted;
        placed.matrix = layer.m_combined;
        placed.composite = m_composites;
        return nullptr;
    }
    // Left alone means since an earlier composite: one composite draws a layer
    // once for each rectangle of its damage, and a layer that changes in every
    // frame would be copied whole in each.
    if (placed.composite == m_composites) return nullptr;
    // What the surface shows of it, and no more than a sixth of the backings'
    // budget for all such copies.
    auto backingRect = gridPixels(layer.m_cover);
    SkMatrix matrix = gridMatrix(layer.m_combined).asM33();
    if (matrix.hasPerspective()) return nullptr;
    SkIRect pixels = matrix.mapRect(SkRect::Make(SkIRect(backingRect))).roundOut();
    if (!pixels.intersect(SkIRect(viewPixels))) return nullptr;
    uint64_t bytes = uint64_t(pixels.width()) * pixels.height() * 4;
    SkBitmap bitmap;
    if (m_placedBytes + bytes > budgetBytes() / 6 ||
        !bitmap.tryAllocPixels(SkImageInfo::Make(pixels.width(), pixels.height(),
                                                 kBGRA_8888_SkColorType, kPremul_SkAlphaType)))
        return nullptr;
    bitmap.eraseColor(SK_ColorTRANSPARENT);
    auto canvas = SkCanvas::MakeRasterDirect(bitmap.info(), bitmap.getPixels(), bitmap.rowBytes());
    if (!canvas) return nullptr;
    matrix.postTranslate(-pixels.x(), -pixels.y());
    canvas->setMatrix(matrix);
    SkPaint paint;
    paint.setAntiAlias(true);
    canvas->drawImage(SkImages::RasterFromPixmap(layer.m_backing.pixmap(), nullptr, nullptr),
                      backingRect.x(), backingRect.y(), SkSamplingOptions(SkFilterMode::kLinear),
                      &paint);
    placed.pixels = WTF::move(bitmap);
    placed.at = {pixels.x(), pixels.y()};
    m_placedBytes += bytes;
    return &placed.pixels;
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
    if (integer) releasePlaced(layer);
    if (!layer.m_backing.isNull()) {
        SkPaint imagePaint;
        imagePaint.setAlphaf(alpha);
        canvas.save();
        if (auto *copy = integer ? nullptr : placed(layer)) {
            canvas.resetMatrix();
            canvas.drawImage(SkImages::RasterFromPixmap(copy->pixmap(), nullptr, nullptr),
                             layer.m_placed.at.x(), layer.m_placed.at.y(), SkSamplingOptions(),
                             &imagePaint);
        } else {
            imagePaint.setAntiAlias(!integer);
            auto image = SkImages::RasterFromPixmap(layer.m_backing.pixmap(), nullptr, nullptr);
            SkSamplingOptions sampling =
                integer ? SkSamplingOptions() : SkSamplingOptions(SkFilterMode::kLinear);
            auto backingRect = gridPixels(layer.m_cover);
            canvas.setMatrix(gridMatrix(layer.m_combined));
            canvas.drawImage(image, backingRect.x(), backingRect.y(), sampling, &imagePaint);
        }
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
    invalidatePresentation();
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
    FloatRect shown(viewRect);
    IntRect pixels = viewPixels;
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
    Vector<CompositingLayer *> path;
    for (auto *at = layer.parent(); at; at = at->parent()) {
        auto &ancestor = static_cast<CompositingLayer &>(*at);
        if (ancestor.opacity() < 1 || ancestor.renderingIsSuppressedIncludingDescendants())
            return;
        if (auto clip = ancestor.childClip(); clip && !clipTo(clip->rect, clip->matrix)) return;
        path.append(&ancestor);
    }
    path.append(&layer);
    // In CSS pixels, all that shows of it, for the layers above and damage.
    IntRect rect = enclosingIntRect(shown);
    if (rect.isEmpty() || pixels.isEmpty()) return;
    if (m_overlay.isNull() &&
        !m_overlay.tryAllocPixels(SkImageInfo::Make(viewPixels.width(), viewPixels.height(),
                                                    kBGRA_8888_SkColorType, kPremul_SkAlphaType)))
        return;
    auto area = SkIRect::MakeXYWH(pixels.x(), pixels.y(), pixels.width(), pixels.height());
    m_overlay.erase(SK_ColorTRANSPARENT, area);
    auto canvas =
        SkCanvas::MakeRasterDirect(m_overlay.info(), m_overlay.getPixels(), m_overlay.rowBytes());
    if (!canvas) return;
    canvas->clipIRect(area);
    // Only what comes after the video's own contents: its children and the
    // layers painted after it.
    m_start = WTF::move(path);
    m_above = true;
    m_drew = false;
    drawLayer(*canvas, static_cast<CompositingLayer &>(*m_root), rect);
    m_above = false;
    auto renderer = layer.videoRenderer();
    if (!renderer) return;
    auto &p = m_presentation;
    p.renderer = WTF::move(renderer);
    p.rect = pixels;
    p.frameRect = frame;
    p.frameSize = IntSize(image->width(), image->height());
    m_presentedRect = rect;
    p.overlaid = m_drew;
    p.shown = layer.m_videoFrame;
    p.valid = true;
    m_presentedVideo = &layer;
    presentationsMade.fetch_add(1, std::memory_order_release);
    presentationsMade.notify_all();
}
}
