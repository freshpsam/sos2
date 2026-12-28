#include "src/shaders/gradients/SkGradientTableSOS2.h"

#include "include/core/SkColorSpace.h"
#include "include/core/SkData.h"
#include "include/core/SkMatrix.h"
#include "include/core/SkSwizzle.h"
#include "include/private/SkMutex.h"
#include "src/core/SkArenaAlloc.h"
#include "src/core/SkChecksum.h"
#include "src/core/SkEffectPriv.h"
#include "src/core/SkMemset.h"
#include "src/core/SkRasterPipeline.h"
#include "src/core/SkRasterPipelineOpContexts.h"
#include "src/core/SkRasterPipelineOpList.h"
#include "src/shaders/gradients/SkConicalGradient.h"
#include "src/shaders/gradients/SkGradientBaseShader.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <utility>
#include <vector>
#if defined(SK_ARM_HAS_NEON)
#include <arm_neon.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#endif

// SOS2: a gradient's colours come from a table, one lookup a pixel in place of the search
// through the stops, the eight gathers and the arithmetic of Skia's stages; on the phones'
// CPUs those were a quarter of a canvas animation's frame. An entry is what those stages give at
// its middle, as an 8-bit premultiplied pixel, and the table has one more before its first and
// after its last, for what lies outside. A table is used where no colour changes by more than
// one level from an entry to the next, so that a pixel is one level off at most: the stops'
// slopes choose the entry count, and the table is checked. A hard stop or a steeper gradient
// has no such table at any size; where it is known how far t moves from a pixel to the next
// (linear and radial gradients under a matrix), it takes a table with sixteen entries or more to
// a pixel, so that a pixel has the colour the gradient has within 1/32 of a pixel of it. The
// others keep the stages. So does a small fill, but where its spans would be shaded from the
// table (GradientSpans below): there it takes a table that is made already, and has one made
// the second time its gradient is asked for, so that a gradient drawn once costs no table and
// one drawn every frame has it from the second. A fill of fewer pixels than its table has
// entries waits for that second time as well.
namespace {

constexpr int kGradientTables = 64;
constexpr size_t kGradientTableBytes = 2 << 20;  // What the tables hold together, at most.
constexpr int kGradientTableSizes[] = {64, 256, 1024, 4096, 16384, 65536};
constexpr float kEntriesAPixel = 16;
constexpr float kSmallFill = 4096;
constexpr float kTinyFill = 256;  // Fewer pixels than looking a table up is worth.
constexpr int kRecentGradients = 16;

enum class TableUse { kStages, kSpans };

struct GradientTable {
    uint32_t hash = 0;
    std::vector<uint8_t> key;
    sk_sp<SkData> pixels;  // count + 2 of them; null: none.
    sk_sp<SkData> native;  // The same in the CPU's own order (kN32_SkColorType), for spans.
    int count = 0;
    bool exact = false;  // No colour changes by more than a level from an entry to the next.
    int head = 0;  // The last of the pixels from the first on that are the first's colour.
    int tail = 0;  // The first of the pixels up to the last that are the last's colour.

    size_t bytes() const {
        return (pixels ? pixels->size() : 0) + (native && native != pixels ? native->size() : 0);
    }
};

// Whether t is x in the gradient's unit space (linear) or the distance from the origin there,
// times `scale` plus `bias` (radial; two circles about one centre are the radius with a twist,
// as SkConicalGradient::appendGradientStages has it).
bool gradient_along(const SkShaderBase& shader, bool* radial, float* scale, float* bias) {
    *radial = false;
    *scale = 1;
    *bias = 0;
    switch (shader.asGradient()) {
        case SkShaderBase::GradientType::kLinear:
            return true;
        case SkShaderBase::GradientType::kRadial:
            *radial = true;
            return true;
        case SkShaderBase::GradientType::kConical: {
            auto& conical = static_cast<const SkConicalGradient&>(shader);
            if (conical.getType() != SkConicalGradient::Type::kRadial) {
                return false;
            }
            *radial = true;
            *scale = std::max(conical.getStartRadius(), conical.getEndRadius()) /
                     conical.getDiffRadius();
            *bias = -conical.getStartRadius() / conical.getDiffRadius();
            return true;
        }
        default:
            return false;
    }
}

// The least that such a t changes from a pixel to the next, where `unit` takes the device's
// pixels to the unit space; 0 where that is not known.
float gradient_rate(bool radial, float scale, const SkMatrix& unit) {
    if (unit.hasPerspective()) {
        return 0;
    }
    const float rate = radial ? unit.getMinScale() * std::abs(scale)
                              : SkPoint::Length(unit.getScaleX(), unit.getSkewX());
    return rate > 0 && std::isfinite(rate) ? rate : 0;
}

// The table's pixels: entry i's middle is at t = (i + 0.5) / entries, and the row starts one
// entry early.
sk_sp<SkData> gradient_table_pixels(int entries,
                                    SkColorSpace* dstCS,
                                    const SkColor4fXformer& colors,
                                    const SkGradient::Interpolation& interpolation,
                                    bool opaque) {
    sk_sp<SkData> pixels = SkData::MakeUninitialized((entries + 2) * sizeof(uint32_t));
    SkSTArenaAlloc<1024> scratch;
    SkRasterPipeline_<256> pipeline;
    pipeline.append(SkRasterPipelineOp::seed_shader);
    pipeline.appendMatrix(&scratch, SkMatrix::ScaleTranslate(1.0f / entries, 0, -1.0f / entries, 0));
    SkGradientBaseShader::AppendGradientFillStages(&pipeline, &scratch, colors.fColors.begin(),
                                                   colors.fPositions, colors.fColors.size());
    SkGradientBaseShader::AppendInterpolatedToDstStages(&pipeline, &scratch, opaque, interpolation,
                                                        colors.fIntermediateColorSpace.get(),
                                                        dstCS);
    SkRasterPipelineContexts::MemoryCtx to = {pixels->writable_data(), 0};
    pipeline.append(SkRasterPipelineOp::store_8888, &to);
    pipeline.run(0, 0, entries + 2, 1);
    return pixels;
}

// `perPixel` is the least that t changes from a pixel to the next, or 0. The table has
// *count + 2 pixels: t's entry is the whole part of t * *count + 1, kept within them. `ends`,
// where given, gets the table's head and tail (GradientTable).
sk_sp<SkData> gradient_table(SkColorType dstColorType,
                             SkColorSpace* dstCS,
                             const SkRect& dstBounds,
                             TableUse use,
                             float perPixel,
                             const SkColor4fXformer& colors,
                             const SkGradient::Interpolation& interpolation,
                             bool opaque,
                             int* count,
                             int ends[2] = nullptr) {
    using ColorSpace = SkGradient::Interpolation::ColorSpace;
    if (dstColorType != kRGBA_8888_SkColorType && dstColorType != kBGRA_8888_SkColorType) {
        return nullptr;
    }
    if (interpolation.fColorSpace != ColorSpace::kDestination &&
        (interpolation.fColorSpace != ColorSpace::kSRGB || (dstCS && !dstCS->isSRGB()))) {
        return nullptr;
    }
    const bool spans = use == TableUse::kSpans;
    const bool sized = !dstBounds.isEmpty();
    const float area = dstBounds.width() * dstBounds.height();
    const bool small = sized && area < kSmallFill;
    if (small && (!spans || area < kTinyFill)) {
        return nullptr;
    }
    const int stops = colors.fColors.size();
    if (stops < 2) {
        return nullptr;
    }

    // The steepest stretch, in levels over the whole gradient. Unpremultiplied colours are
    // multiplied by their alpha afterwards, which changes with them.
    float steepest = 0;
    bool hard = false;
    for (int i = 0; i + 1 < stops; i++) {
        const SkPMColor4f& from = colors.fColors[i];
        const SkPMColor4f& to = colors.fColors[i + 1];
        const float change = 255 * (std::max({std::abs(to.fR - from.fR), std::abs(to.fG - from.fG),
                                              std::abs(to.fB - from.fB)}) +
                                    std::abs(to.fA - from.fA));
        const float gap = colors.fPositions ? colors.fPositions[i + 1] - colors.fPositions[i]
                                            : 1.0f / (stops - 1);
        if (!(change > 0)) {
            if (change != 0) {
                return nullptr;
            }
        } else if (!(gap > 0)) {
            hard = true;
        } else {
            steepest = std::max(steepest, change / gap);
        }
    }
    // The smallest table that is exact, and the smallest that places its entries finely enough.
    int exact = 0;
    int placed = 0;
    for (int size : kGradientTableSizes) {
        if (!exact && !hard && steepest <= size) {
            exact = size;
        }
        if (!placed && perPixel > 0 && size * perPixel >= kEntriesAPixel) {
            placed = size;
        }
    }
    if (!exact && !placed) {
        return nullptr;
    }
    int entries = exact && (!placed || exact <= placed) ? exact : placed;

    std::vector<uint8_t> key;
    auto add = [&key](const void* data, size_t size) {
        auto bytes = static_cast<const uint8_t*>(data);
        key.insert(key.end(), bytes, bytes + size);
    };
    const uint64_t space = dstCS ? dstCS->hash() : 0;
    const uint8_t flags[] = {static_cast<uint8_t>(interpolation.fColorSpace),
                             static_cast<uint8_t>(interpolation.fInPremul),
                             static_cast<uint8_t>(interpolation.fHueMethod),
                             static_cast<uint8_t>(opaque),
                             static_cast<uint8_t>(colors.fPositions != nullptr)};
    key.reserve(sizeof(space) + sizeof(flags) + stops * (sizeof(SkPMColor4f) + sizeof(float)));
    add(&space, sizeof(space));
    add(flags, sizeof(flags));
    add(colors.fColors.begin(), stops * sizeof(SkPMColor4f));
    if (colors.fPositions) {
        add(colors.fPositions, stops * sizeof(float));
    }
    const uint32_t hash = SkChecksum::Hash32(key.data(), key.size());

    static SkMutex& mutex = *new SkMutex;
    static GradientTable* tables = new GradientTable[kGradientTables];
    static int next = 0;
    static size_t total = 0;
    static uint32_t recent[kRecentGradients];  // Gradients that wait for their second time.
    static int nextRecent = 0;
    int slot = -1;  // This gradient's table that does not do here, to be replaced.
    {
        SkAutoMutexExclusive lock(mutex);
        for (int i = 0; i < kGradientTables && slot < 0; i++) {
            const GradientTable& table = tables[i];
            if (table.hash == hash && table.key == key) {
                if (table.pixels && (table.exact || (placed && table.count >= placed))) {
                    *count = table.count;
                    if (ends) {
                        ends[0] = table.head;
                        ends[1] = table.tail;
                    }
                    return spans ? table.native : table.pixels;
                }
                if (!table.pixels && !placed) {
                    return nullptr;
                }
                slot = i;
            }
        }
        if (slot < 0 && sized && (small || area < entries) &&
            std::find(recent, recent + kRecentGradients, hash) == recent + kRecentGradients) {
            recent[nextRecent] = hash;
            nextRecent = (nextRecent + 1) % kRecentGradients;
            return nullptr;
        }
    }

    sk_sp<SkData> pixels = gradient_table_pixels(entries, dstCS, colors, interpolation, opaque);
    bool isExact = entries == exact;
    if (isExact) {
        const uint8_t* bytes = pixels->bytes();
        for (int i = 0; i < (entries + 1) * 4 && isExact; i++) {
            isExact = std::abs(bytes[i + 4] - bytes[i]) <= 1;
        }
    }
    if (!isExact && entries != placed) {
        entries = placed;
        pixels = entries ? gradient_table_pixels(entries, dstCS, colors, interpolation, opaque)
                         : nullptr;
    }

    // store_8888 wrote red first.
    sk_sp<SkData> native = pixels;
    if (pixels && kN32_SkColorType != kRGBA_8888_SkColorType) {
        native = SkData::MakeUninitialized(pixels->size());
        SkSwapRB(static_cast<uint32_t*>(native->writable_data()),
                 static_cast<const uint32_t*>(pixels->data()), entries + 2);
    }

    int head = 0;
    int tail = entries + 1;
    if (pixels) {
        auto all = static_cast<const uint32_t*>(pixels->data());
        while (head < entries + 1 && all[head + 1] == all[0]) {
            head++;
        }
        while (tail > 0 && all[tail - 1] == all[entries + 1]) {
            tail--;
        }
    }
    if (ends) {
        ends[0] = head;
        ends[1] = tail;
    }

    SkAutoMutexExclusive lock(mutex);
    GradientTable& table = tables[slot >= 0 ? slot : next];
    if (slot < 0) {
        next = (next + 1) % kGradientTables;
    }
    total -= table.bytes();
    table.hash = hash;
    table.key = std::move(key);
    table.pixels = pixels;
    table.native = native;
    table.count = entries;
    table.exact = isExact;
    table.head = head;
    table.tail = tail;
    total += table.bytes();
    // The oldest of the others go while there is too much.
    for (int i = 0; i < kGradientTables && total > kGradientTableBytes; i++) {
        GradientTable& old = tables[(next + i) % kGradientTables];
        if (&old != &table) {
            total -= old.bytes();
            old = GradientTable();
        }
    }
    *count = entries;
    return spans ? native : pixels;
}

// SOS2: where a paint asks for nothing but the gradient over what is there, SkBlitter::Choose
// takes SkARGB32_Shader_Blitter, and the table's pixels go into the destination's rows a span at
// a time, through no pipeline. GCC's 32-bit ARM code keeps a stage's eight-lane vectors in
// memory, and the gradients' stages were over half of what a canvas animation ran there (in
// QEMU, 2026-12-27). A pixel's t is worked out as the stages work it out (seed_shader, the
// matrix, xy_to_radius and the twist of two circles about one centre), operation for operation,
// and its entry is placed and clamped as matrix_scale_translate and gather_8888 do it, so the
// pixels are the pipeline's. Where a span runs through a stretch of the table that is all one
// colour at either end of it, which is what lies before and after the gradient, a clear or a
// flat end of it, and every row of a gradient that runs straight down, that colour is written
// and nothing looked up.
class GradientSpans final : public SkShaderBase::Context {
public:
    // t is x in the unit space, or with radial the distance from its origin, times scale plus
    // bias.
    GradientSpans(const SkShaderBase& shader, const SkShaderBase::ContextRec& rec,
                  sk_sp<SkData> table, int entries, const int ends[2], const SkMatrix& unit,
                  bool radial, float scale, float bias, bool opaque)
            : Context(shader, rec)
            , fTable(std::move(table))
            , fPixels(static_cast<const SkPMColor*>(fTable->data()))
            , fEntries(entries)
            , fHead(ends[0])
            , fTail(ends[1])
            , fUnit(unit)
            , fRadial(radial)
            , fTwist(scale != 1 || bias != 0)
            , fScale(scale)
            , fBias(bias)
            , fRadius(((ends[1] + 1.0) / entries - bias) / scale)
            , fNear(scale > 0 && fRadius > 0 ? static_cast<float>(fRadius * fRadius) : 0)
            , fOpaque(opaque) {}

    uint32_t getFlags() const override { return fOpaque ? SkShaderBase::kOpaqueAlpha_Flag : 0; }

    void shadeSpan(int x, int y, SkPMColor dst[], int count) override {
        // The pixels' centres in the unit space: x' = x sx + (y kx + tx), and y' alike.
        const float cy = y + 0.5f;
        const float sx = fUnit.getScaleX(), ox = cy * fUnit.getSkewX() + fUnit.getTranslateX();
        const float ky = fUnit.getSkewY(), oy = cy * fUnit.getScaleY() + fUnit.getTranslateY();
        const SkPMColor* pixels = fPixels;
        int from = 0, to = count;
        if (count >= kRun) {
            SkPMColor left, right;
            this->ends(x, sx, ox, ky, oy, count, &from, &to, &left, &right);
            if (from > 0) {
                SkOpts::memset32(dst, left, from);
            }
            if (to < count) {
                SkOpts::memset32(dst + to, right, count - to);
            }
        }
        int entry[4];
        int i = from;
        for (; i + 4 <= to; i += 4) {
            this->entries(static_cast<float>(x + i), sx, ox, ky, oy, entry);
            dst[i + 0] = pixels[entry[0]];
            dst[i + 1] = pixels[entry[1]];
            dst[i + 2] = pixels[entry[2]];
            dst[i + 3] = pixels[entry[3]];
        }
        if (i < to) {
            this->entries(static_cast<float>(x + i), sx, ox, ky, oy, entry);
            for (int k = 0; i < to; i++, k++) {
                dst[i] = pixels[entry[k]];
            }
        }
    }

private:
    static constexpr int kRun = 16;  // A shorter span is not worth looking at as a whole.

    // The pixels of a span of `count` from x that have to be looked up: [*from, *to). Those
    // before them all have *left and those after them all *right, each being two entries or more
    // inside the stretch of one colour at an end of the table (a pixel's own arithmetic, in
    // single precision, is within a small part of an entry of this). A span whose pixels all
    // have one t is all *left. Most spans are told to have no such pixels by their two ends.
    void ends(int x, float sx, float ox, float ky, float oy, int count, int* from, int* to,
              SkPMColor* left, SkPMColor* right) const {
        const SkPMColor first = fPixels[0], last = fPixels[fEntries + 1];
        *from = 0;
        *to = count;
        const float centre = x + 0.5f, steps = count - 1;
        // A place in the span, kept within it; what is not a number gives `none`.
        auto within = [count](double at, int none) {
            return at >= count ? count : at > 0 ? static_cast<int>(at) : at <= 0 ? 0 : none;
        };
        const double x0 = x + 0.5;
        if (!fRadial) {
            if (sx == 0) {
                // As entries() has it for every pixel.
                const float at = ox * static_cast<float>(fEntries) + 1;
                const float end = fEntries + 1;
                *left = fPixels[at > 0 ? (at < end ? static_cast<int>(at) : fEntries + 1) : 0];
                *from = *to = count;
                return;
            }
            // Pixel i's place among the table's pixels is a i + b; between the two stretches at
            // both ends of the span, it is between them all along it.
            const float start = (centre * sx + ox) * fEntries + 1, end = start + steps * sx * fEntries;
            if (std::min(start, end) > fHead && std::max(start, end) < fTail) {
                return;
            }
            const double a = static_cast<double>(sx) * fEntries;
            const double b = (x0 * sx + ox) * fEntries + 1;
            const double head = (fHead - 1 - b) / a, tail = (fTail + 2 - b) / a;
            if (a > 0) {
                *left = first;
                *right = last;
                *from = within(std::floor(head), 0);
                *to = within(std::ceil(tail), count);
            } else {
                *left = last;
                *right = first;
                *from = within(std::floor(tail), 0);
                *to = within(std::ceil(head) + 1, count);
            }
        } else {
            // The last stretch alone, where t grows with the radius: its pixels are those from
            // `radius` outwards, and the span's pixel i is at p + i d.
            // A span whose two ends are nearer the origin than that is nearer all along.
            *left = *right = last;
            const float fx = centre * sx + ox, fy = centre * ky + oy;
            const float gx = fx + steps * sx, gy = fy + steps * ky;
            if (!(fScale > 0) || (fx * fx + fy * fy < fNear && gx * gx + gy * gy < fNear)) {
                return;
            }
            const double radius = fRadius;
            const double dx = sx, dy = ky, px = x0 * sx + ox, py = x0 * ky + oy;
            const double dd = dx * dx + dy * dy, pd = px * dx + py * dy, pp = px * px + py * py;
            if (!(dd > 0)) {
                return;
            }
            const double inside = pd * pd - dd * (pp - radius * radius);
            if (radius <= 0 || inside <= 0) {
                *from = *to = count;
                return;
            }
            if (!(inside > 0)) {
                return;
            }
            const double nearest = -pd / dd, half = std::sqrt(inside) / dd;
            *from = within(std::floor(nearest - half), 0);
            *to = within(std::ceil(nearest + half) + 1, count);
        }
        if (*from > *to) {
            *from = *to;
        }
    }

    // The four pixels from x: where each one's is among the table's pixels.
    void entries(float x, float sx, float ox, float ky, float oy, int entry[4]) const {
        const float count = fEntries, last = fEntries + 1;
#if defined(SK_ARM_HAS_NEON)
        static const float kCentres[4] = {0.5f, 1.5f, 2.5f, 3.5f};
        const float32x4_t xs = vaddq_f32(vdupq_n_f32(x), vld1q_f32(kCentres));
        float32x4_t t = vaddq_f32(vmulq_f32(xs, vdupq_n_f32(sx)), vdupq_n_f32(ox));
        if (fRadial) {
            const float32x4_t ys = vaddq_f32(vmulq_f32(xs, vdupq_n_f32(ky)), vdupq_n_f32(oy));
            const float32x4_t square = vaddq_f32(vmulq_f32(t, t), vmulq_f32(ys, ys));
#if defined(SK_CPU_ARM64)
            t = vsqrtq_f32(square);
#else
            // As the stages' sqrt_ where NEON has no square root: an estimate of its inverse,
            // refined twice.
            float32x4_t inverse = vrsqrteq_f32(square);
            inverse = vmulq_f32(inverse, vrsqrtsq_f32(square, vmulq_f32(inverse, inverse)));
            inverse = vmulq_f32(inverse, vrsqrtsq_f32(square, vmulq_f32(inverse, inverse)));
            t = vmulq_f32(square, inverse);
#endif
            if (fTwist) {
                t = vaddq_f32(vmulq_f32(t, vdupq_n_f32(fScale)), vdupq_n_f32(fBias));
            }
        }
        // What is not a number takes the first pixel.
        const float32x4_t zero = vdupq_n_f32(0), top = vdupq_n_f32(last);
        float32x4_t at = vaddq_f32(vmulq_f32(t, vdupq_n_f32(count)), vdupq_n_f32(1));
        at = vbslq_f32(vcgtq_f32(at, zero), at, zero);
        at = vbslq_f32(vcltq_f32(at, top), at, top);
        const int32x4_t whole = vcvtq_s32_f32(at);
        entry[0] = vgetq_lane_s32(whole, 0);
        entry[1] = vgetq_lane_s32(whole, 1);
        entry[2] = vgetq_lane_s32(whole, 2);
        entry[3] = vgetq_lane_s32(whole, 3);
#elif defined(__SSE2__)
        const __m128 xs = _mm_add_ps(_mm_set1_ps(x), _mm_setr_ps(0.5f, 1.5f, 2.5f, 3.5f));
        __m128 t = _mm_add_ps(_mm_mul_ps(xs, _mm_set1_ps(sx)), _mm_set1_ps(ox));
        if (fRadial) {
            const __m128 ys = _mm_add_ps(_mm_mul_ps(xs, _mm_set1_ps(ky)), _mm_set1_ps(oy));
            t = _mm_sqrt_ps(_mm_add_ps(_mm_mul_ps(t, t), _mm_mul_ps(ys, ys)));
            if (fTwist) {
                t = _mm_add_ps(_mm_mul_ps(t, _mm_set1_ps(fScale)), _mm_set1_ps(fBias));
            }
        }
        // What is not a number takes the first pixel: max gives its second operand for it.
        const __m128 at = _mm_min_ps(_mm_max_ps(_mm_add_ps(_mm_mul_ps(t, _mm_set1_ps(count)),
                                                           _mm_set1_ps(1)),
                                                _mm_setzero_ps()),
                                     _mm_set1_ps(last));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(entry), _mm_cvttps_epi32(at));
#else
        for (int k = 0; k < 4; k++) {
            const float xs = x + (k + 0.5f);
            float t = xs * sx + ox;
            if (fRadial) {
                const float ys = xs * ky + oy;
                t = std::sqrt(t * t + ys * ys);
                if (fTwist) {
                    t = t * fScale + fBias;
                }
            }
            const float at = t * count + 1;
            entry[k] = at > 0 ? (at < last ? static_cast<int>(at) : fEntries + 1) : 0;
        }
#endif
    }

    const sk_sp<SkData> fTable;
    const SkPMColor* const fPixels;
    const int fEntries;
    const int fHead;
    const int fTail;
    const SkMatrix fUnit;
    const bool fRadial;
    const bool fTwist;
    const float fScale;
    const float fBias;
    // With radial, where t grows with the radius: the radius from which on a pixel is two
    // entries or more inside the table's last stretch, and its square, or 0 for none.
    const double fRadius;
    const float fNear;
    const bool fOpaque;
};

}  // namespace

bool SkGradientTable::AppendStages(const SkGradientBaseShader& shader,
                                   const SkStageRec& rec,
                                   const SkShaders::MatrixRec& mRec,
                                   const SkColor4fXformer& colors) {
    int entries = 0;
    float perPixel = 0;
    bool radial;
    float scale, bias;
    if (mRec.totalMatrixIsValid() && gradient_along(shader, &radial, &scale, &bias)) {
        if (const std::optional<SkMatrix> inverse = mRec.totalInverse()) {
            perPixel = gradient_rate(radial, scale,
                                     SkMatrix::Concat(shader.getGradientMatrix(), *inverse));
        }
    }
    sk_sp<SkData> table = gradient_table(rec.fDstColorType, rec.fDstCS, rec.fDstBounds,
                                         TableUse::kStages, perPixel, colors,
                                         shader.getInterpolation(), shader.colorsAreOpaque(),
                                         &entries);
    if (!table) {
        return false;
    }
    SkRasterPipeline* p = rec.fPipeline;
    SkArenaAlloc* alloc = rec.fAlloc;
    // Where t's pixel is in the row of pixels the table is, its first for what is before 0
    // and its last for what is after 1; gather_8888 keeps it within the row.
    p->appendMatrix(alloc, SkMatrix::ScaleTranslate(entries, 0, 1, 0));
    auto* gather = alloc->make<SkRasterPipelineContexts::GatherCtx>();
    gather->pixels = table->data();
    gather->stride = entries + 2;
    gather->width = entries + 2;
    gather->height = 1;
    p->append(SkRasterPipelineOp::gather_8888, gather);
    alloc->make<sk_sp<SkData>>(std::move(table));
    return true;
}

SkShaderBase::Context* SkGradientTable::MakeContext(const SkGradientBaseShader& shader,
                                                    const SkShaderBase::ContextRec& rec,
                                                    SkArenaAlloc* alloc) {
    if (shader.getTileMode() != SkTileMode::kClamp || rec.fPaintAlpha != 0xFF) {
        return nullptr;
    }
    bool radial;
    float scale, bias;
    if (!gradient_along(shader, &radial, &scale, &bias)) {
        return nullptr;
    }
    const std::optional<SkMatrix> inverse = rec.fMatrixRec.totalInverse();
    if (!inverse) {
        return nullptr;
    }
    const SkMatrix unit = SkMatrix::Concat(shader.getGradientMatrix(), *inverse);
    if (unit.hasPerspective()) {
        return nullptr;
    }
    SkColor4fXformer colors(&shader, rec.fDstColorSpace);
    const bool opaque = shader.colorsAreOpaque();
    int entries = 0;
    int ends[2];
    sk_sp<SkData> table = gradient_table(rec.fDstColorType, rec.fDstColorSpace, rec.fDstBounds,
                                         TableUse::kSpans, gradient_rate(radial, scale, unit),
                                         colors, shader.getInterpolation(), opaque, &entries,
                                         ends);
    if (!table) {
        return nullptr;
    }
    return alloc->make<GradientSpans>(shader, rec, std::move(table), entries, ends, unit, radial,
                                      scale, bias, opaque);
}
