#include "config.h"
#include "DropShadowSOS2.h"

#include "FloatRect.h"
#include "FloatSize.h"
#include "IntRect.h"
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkBitmap.h>
#include <skia/core/SkBlurTypes.h>
#include <skia/core/SkCanvas.h>
#include <skia/core/SkColorSpace.h>
#include <skia/core/SkImage.h>
#include <skia/core/SkMaskFilter.h>
#include <skia/core/SkSurface.h>
#include <skia/private/SkBandsSOS2.h>
#include <skia/private/SkMalloc.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END
#include <algorithm>
#include <array>
#include <cstring>
#include <wtf/Lock.h>
#include <wtf/MonotonicTime.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/RunLoop.h>
#include <wtf/Vector.h>

#if defined(__ARM_NEON)
#include <arm_neon.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace WebCore {

// A drop shadow is its source's alpha, blurred, in the shadow's color, yet
// Skia's filter blurs all four channels at full size: under a canvas 840
// pixels wide that its page drew on in every frame, a shadow of deviation 22
// took 57 of a frame's 88 ms. So only the alpha is blurred, as a mask, and
// where the deviation is above largeShadowSigma, on a copy reduced until it is
// reducedShadowSigma, as wide Gaussian blurs are (FEGaussianBlurSkiaApplier.cpp).
// Skia draws a mask, and resizes one, a pixel at a time through its pipeline,
// which took as long as the blur it replaced: the loops below reduce the
// alpha, enlarge the mask and give it the shadow's color.
static constexpr float largeShadowSigma = 8;
static constexpr float reducedShadowSigma = 4;

// Calls rows(first, end, thread) for the rows [0, count), a band of them at a time on every CPU
// the process has (SkBandsSOS2.h), as Skia paints a large fill; or all at once here, where the
// rows have too few pixels to gain by it. No two calls at once have the same thread.
template<typename Rows> static void shadowRowsInBands(int count, int bandRows, int64_t pixels, const Rows& rows)
{
    static constexpr int64_t fewPixels = 32768;
    struct Bands {
        const Rows& rows;
        int count;
        int bandRows;
    } bands { rows, count, bandRows };
    int bandCount = (count + bandRows - 1) / bandRows;
    if (bandCount > 1 && pixels >= fewPixels && SkBands::Threads() > 1
        && SkBands::Run(bandCount, [](void* context, int band, int thread) {
            auto& bands = *static_cast<Bands*>(context);
            int first = band * bands.bandRows;
            bands.rows(first, std::min(bands.count, first + bands.bandRows), thread);
        }, &bands))
        return;
    rows(0, count, 0);
}

// Adds a row's alphas, `step` bytes apart, to its columns' sums, sixteen or
// eight of them at a time. The row's last are added one by one, so that no
// load reaches past the pixel of the last alpha.
static void addAlphaRow(const uint8_t* alpha, size_t step, int width, uint16_t* sums)
{
    int x = 0;
#if defined(__ARM_NEON)
    if (step == 4) {
        for (; x + 17 <= width; x += 16) {
            uint8x16_t alphas = vld4q_u8(alpha + 4 * x).val[0];
            vst1q_u16(sums + x, vaddw_u8(vld1q_u16(sums + x), vget_low_u8(alphas)));
            vst1q_u16(sums + x + 8, vaddw_u8(vld1q_u16(sums + x + 8), vget_high_u8(alphas)));
        }
    } else if (step == 1) {
        for (; x + 16 <= width; x += 16) {
            uint8x16_t alphas = vld1q_u8(alpha + x);
            vst1q_u16(sums + x, vaddw_u8(vld1q_u16(sums + x), vget_low_u8(alphas)));
            vst1q_u16(sums + x + 8, vaddw_u8(vld1q_u16(sums + x + 8), vget_high_u8(alphas)));
        }
    }
#elif defined(__SSE2__)
    if (step == 4) {
        const __m128i low = _mm_set1_epi32(0xFF);
        for (; x + 9 <= width; x += 8) {
            __m128i first = _mm_and_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(alpha + 4 * x)), low);
            __m128i second = _mm_and_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(alpha + 4 * x + 16)), low);
            auto* sum = reinterpret_cast<__m128i*>(sums + x);
            _mm_storeu_si128(sum, _mm_add_epi16(_mm_loadu_si128(sum), _mm_packs_epi32(first, second)));
        }
    } else if (step == 1) {
        const __m128i zero = _mm_setzero_si128();
        for (; x + 8 <= width; x += 8) {
            __m128i alphas = _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(alpha + x)), zero);
            auto* sum = reinterpret_cast<__m128i*>(sums + x);
            _mm_storeu_si128(sum, _mm_add_epi16(_mm_loadu_si128(sum), alphas));
        }
    }
#endif
    for (; x < width; ++x)
        sums[x] += alpha[x * step];
}

// Each of the reduced mask's pixels is the mean of a block of alphas, `step`
// bytes apart, so that every pixel counts: block (x, y) is the source's
// columns [x * width / reduced.width(), (x + 1) * width / reduced.width()),
// and its rows likewise. `opaque`, as large, gets 1 for a block whose every
// alpha is 255. A block's rows are added down their columns first
// (addAlphaRow), then the columns across the block: one at a time, the alphas
// of a canvas 560 pixels wide were 3% of each of its frames on x64, and more
// on the phones.
static void reduceAlpha(const uint8_t* alpha, size_t rowBytes, size_t step, int width, int height, const SkBitmap& reduced, const SkBitmap& opaque)
{
    static constexpr int rowsAtOnce = 256; // As many alphas as a column's 16 bits hold.
    int reducedWidth = reduced.width();
    int reducedHeight = reduced.height();
    Vector<int> edges(reducedWidth + 1);
    for (int x = 0; x <= reducedWidth; ++x)
        edges[x] = static_cast<int64_t>(x) * width / reducedWidth;
    const int* edge = edges.span().data();
    std::array<Vector<uint32_t>, SkBands::kMaxThreads> threadSums;
    for (auto& sums : threadSums)
        sums.grow(reducedWidth);
    std::array<Vector<uint16_t>, SkBands::kMaxThreads> threadColumns;
    for (auto& columns : threadColumns)
        columns.grow(width);
    shadowRowsInBands(reducedHeight, 4, static_cast<int64_t>(width) * height, [&](int first, int end, int thread) {
        uint32_t* sums = threadSums[thread].mutableSpan().data();
        uint16_t* columns = threadColumns[thread].mutableSpan().data();
        for (int y = first; y < end; ++y) {
            int top = static_cast<int64_t>(y) * height / reducedHeight;
            int bottom = static_cast<int64_t>(y + 1) * height / reducedHeight;
            std::fill_n(sums, reducedWidth, 0);
            for (int row = top; row < bottom;) {
                int last = std::min(bottom, row + rowsAtOnce);
                std::fill_n(columns, width, 0);
                for (; row < last; ++row)
                    addAlphaRow(alpha + row * rowBytes, step, width, columns);
                for (int x = 0; x < reducedWidth; ++x) {
                    uint32_t sum = 0;
                    for (int column = edge[x]; column < edge[x + 1]; ++column)
                        sum += columns[column];
                    sums[x] += sum;
                }
            }
            uint8_t* pixels = reduced.getAddr8(0, y);
            uint8_t* solid = opaque.getAddr8(0, y);
            for (int x = 0; x < reducedWidth; ++x) {
                uint32_t count = (edge[x + 1] - edge[x]) * (bottom - top);
                pixels[x] = (sums[x] + count / 2) / count;
                solid[x] = sums[x] == 255 * count;
            }
        }
    });
}

// The source as it is drawn over the shadow afterwards, its first pixel at
// `at` in the shadow's: where it is opaque the shadow never shows, and is left
// clear. Under a wheel that is most of it. Either the source's pixels are
// looked at, or, where its alpha was reduced, `opaque` has what reduceAlpha()
// found of its blocks: then the shadow is made without the source, and one made
// before from the same blocks is the same (shadowCache()).
struct ShadowCover {
    const SkPixmap* pixels { nullptr };
    const SkBitmap* opaque { nullptr };
    IntSize size;
    IntPoint at;
};

// The shadow at its size, from `start` within the mask as enlarged: two of the
// mask's rows mix into one, that row's neighbors into each pixel's alpha, and
// `colors` has the shadow's pixel for it.
static void enlargeShadowMask(const SkBitmap& mask, const SkBitmap& shadow, float scaleX, float scaleY, FloatSize start, const std::array<SkPMColor, 256>& colors, const ShadowCover& cover)
{
    static constexpr int coveredRun = 16;
    struct Column {
        uint16_t left;
        uint16_t right;
        uint16_t weight;
    };
    int maskWidth = mask.width();
    int maskHeight = mask.height();
    int width = shadow.width();
    int height = shadow.height();
    Vector<Column> columns(width);
    for (int x = 0; x < width; ++x) {
        float position = (x + 0.5f + start.width()) * scaleX - 0.5f;
        float whole = std::floor(position);
        int left = static_cast<int>(whole);
        columns[x] = { static_cast<uint16_t>(std::clamp(left, 0, maskWidth - 1)), static_cast<uint16_t>(std::clamp(left + 1, 0, maskWidth - 1)), static_cast<uint16_t>((position - whole) * 256) };
    }
    // The block of the source that each of the shadow's columns, and each of
    // its rows, falls in: -1 outside the source.
    Vector<int16_t> blockColumns;
    Vector<int16_t> blockRows;
    if (cover.opaque) {
        blockColumns.fill(-1, width);
        blockRows.fill(-1, height);
        int blocksAcross = cover.opaque->width();
        int blocksDown = cover.opaque->height();
        for (int block = 0; block < blocksAcross; ++block) {
            int first = static_cast<int64_t>(block) * cover.size.width() / blocksAcross + cover.at.x();
            int end = static_cast<int64_t>(block + 1) * cover.size.width() / blocksAcross + cover.at.x();
            for (int x = std::max(first, 0); x < std::min(end, width); ++x)
                blockColumns[x] = block;
        }
        for (int block = 0; block < blocksDown; ++block) {
            int first = static_cast<int64_t>(block) * cover.size.height() / blocksDown + cover.at.y();
            int end = static_cast<int64_t>(block + 1) * cover.size.height() / blocksDown + cover.at.y();
            for (int y = std::max(first, 0); y < std::min(end, height); ++y)
                blockRows[y] = block;
        }
    }
    std::array<Vector<uint8_t>, SkBands::kMaxThreads> threadRows;
    for (auto& row : threadRows)
        row.grow(maskWidth);
    bool coverIsOpaque = cover.pixels && cover.pixels->isOpaque();
    shadowRowsInBands(height, 16, static_cast<int64_t>(width) * height, [&](int first, int last, int thread) {
        auto& row = threadRows[thread];
        for (int y = first; y < last; ++y) {
            float position = (y + 0.5f + start.height()) * scaleY - 0.5f;
            float whole = std::floor(position);
            int top = static_cast<int>(whole);
            unsigned weight = static_cast<unsigned>((position - whole) * 256);
            const uint8_t* upper = mask.getAddr8(0, std::clamp(top, 0, maskHeight - 1));
            const uint8_t* lower = mask.getAddr8(0, std::clamp(top + 1, 0, maskHeight - 1));
            for (int x = 0; x < maskWidth; ++x)
                row[x] = (upper[x] * (256 - weight) + lower[x] * weight + 128) >> 8;
            SkPMColor* pixels = shadow.getAddr32(0, y);
            const uint32_t* covering = nullptr;
            int coverFrom = 0;
            int coverTo = 0;
            if (cover.pixels && y >= cover.at.y() && y - cover.at.y() < cover.pixels->height()) {
                covering = cover.pixels->addr32(0, y - cover.at.y());
                coverFrom = std::max(0, cover.at.x());
                coverTo = std::min(width, cover.at.x() + cover.pixels->width());
            }
            const uint8_t* solid = cover.opaque && blockRows[y] >= 0 ? cover.opaque->getAddr8(0, blockRows[y]) : nullptr;
            for (int x = 0; x < width;) {
                int end = std::min(width, x + coveredRun);
                bool covered = false;
                if (solid) {
                    int firstBlock = blockColumns[x];
                    int lastBlock = blockColumns[end - 1];
                    covered = firstBlock >= 0 && lastBlock >= 0;
                    for (int block = firstBlock; covered && block <= lastBlock; ++block)
                        covered = solid[block];
                } else if (covering && x >= coverFrom && end <= coverTo) {
                    uint32_t all = 0xFF000000;
                    if (!coverIsOpaque) {
                        for (int i = x; i < end; ++i)
                            all &= covering[i - cover.at.x()];
                    }
                    covered = all >> 24 == 0xFF;
                }
                if (covered) {
                    for (; x < end; ++x)
                        pixels[x] = 0;
                    continue;
                }
                for (; x < end; ++x) {
                    auto& column = columns[x];
                    pixels[x] = colors[(row[column.left] * (256 - column.weight) + row[column.right] * column.weight + 128) >> 8];
                }
            }
        }
    });
}

// The last shadows made from reduced alpha, for a source that changes within
// its outline: a wheel that turns keeps its shadow, yet the filter runs anew
// on every frame. A shadow is as the reduced alpha, the blocks its source
// hides and its measures make it, so one made from the same is the same, and
// only the reducing, which reads the source, is done again. They are let go a
// few seconds after their last use.
struct CachedShadow {
    struct Measures {
        int width;
        int height;
        int sourceWidth;
        int sourceHeight;
        int resultWidth;
        int resultHeight;
        int sourceX;
        int sourceY;
        float sigma;
        float x;
        float y;
        SkColor color;
        bool operator==(const Measures&) const = default;
    };
    Measures measures;
    sk_sp<SkColorSpace> colorSpace;
    Vector<uint8_t> blocks; // The reduced alpha's rows, then the opaque blocks'.
    sk_sp<SkImage> shadow;
    IntPoint at;
    MonotonicTime used;
};

static constexpr size_t cachedShadows = 3;
static constexpr size_t cachedShadowBytes = 16 * MB;
static constexpr Seconds cachedShadowLife = 3_s;

static Lock shadowCacheLock;
static Vector<CachedShadow>& shadowCache() WTF_REQUIRES_LOCK(shadowCacheLock)
{
    static NeverDestroyed<Vector<CachedShadow>> cache;
    return cache;
}
static bool shadowCachePurgeDue WTF_GUARDED_BY_LOCK(shadowCacheLock);

static void purgeShadowCacheSoon() WTF_REQUIRES_LOCK(shadowCacheLock);

static void purgeShadowCache()
{
    Locker locker { shadowCacheLock };
    auto now = MonotonicTime::now();
    shadowCache().removeAllMatching([&](auto& entry) {
        return now - entry.used >= cachedShadowLife;
    });
    shadowCachePurgeDue = false;
    if (!shadowCache().isEmpty())
        purgeShadowCacheSoon();
}

static void purgeShadowCacheSoon()
{
    // A timer starts on its own thread; a shadow made on another waits for the next.
    if (shadowCachePurgeDue || !RunLoop::isMain())
        return;
    shadowCachePurgeDue = true;
    RunLoop::mainSingleton().dispatchAfter(cachedShadowLife, [] {
        purgeShadowCache();
    });
}

static Vector<uint8_t> shadowBlocks(const SkBitmap& reduced, const SkBitmap& opaque)
{
    size_t row = reduced.width();
    Vector<uint8_t> blocks(2 * row * reduced.height());
    for (int y = 0; y < reduced.height(); ++y) {
        memcpy(blocks.mutableSpan().subspan(y * row).data(), reduced.getAddr8(0, y), row);
        memcpy(blocks.mutableSpan().subspan((reduced.height() + y) * row).data(), opaque.getAddr8(0, y), row);
    }
    return blocks;
}

static sk_sp<SkImage> cachedShadow(const CachedShadow::Measures& measures, SkColorSpace* colorSpace, const Vector<uint8_t>& blocks, IntPoint& at)
{
    Locker locker { shadowCacheLock };
    for (auto& entry : shadowCache()) {
        if (entry.measures != measures || !SkColorSpace::Equals(entry.colorSpace.get(), colorSpace) || entry.blocks != blocks)
            continue;
        entry.used = MonotonicTime::now();
        at = entry.at;
        return entry.shadow;
    }
    return nullptr;
}

static void cacheShadow(const CachedShadow::Measures& measures, sk_sp<SkColorSpace>&& colorSpace, Vector<uint8_t>&& blocks, const sk_sp<SkImage>& shadow, IntPoint at)
{
    size_t bytes = shadow->imageInfo().computeMinByteSize();
    if (bytes > cachedShadowBytes)
        return;
    Locker locker { shadowCacheLock };
    auto& cache = shadowCache();
    auto held = [&] {
        size_t sum = bytes;
        for (auto& entry : cache)
            sum += entry.shadow->imageInfo().computeMinByteSize();
        return sum;
    };
    // The one used longest ago goes first.
    while (!cache.isEmpty() && (cache.size() >= cachedShadows || held() > cachedShadowBytes)) {
        size_t oldest = 0;
        for (size_t i = 1; i < cache.size(); ++i) {
            if (cache[i].used < cache[oldest].used)
                oldest = i;
        }
        cache.removeAt(oldest);
    }
    cache.append({ measures, WTF::move(colorSpace), WTF::move(blocks), shadow, at, MonotonicTime::now() });
    purgeShadowCacheSoon();
}

bool drawShadowOfAlpha(SkCanvas& canvas, IntSize resultSize, sk_sp<SkColorSpace> colorSpace, const sk_sp<SkImage>& image, float sigma, SkColor color, FloatPoint position, IntPoint sourcePosition)
{
    SkPixmap pixels;
    SkBitmap source;
    if (!image || image->width() <= 0 || image->height() <= 0 || image->width() > 16384 || image->height() > 16384 || !image->peekPixels(&pixels) || !source.installPixels(pixels))
        return false;
    // The result's pixels are the canvas's: then the source's pixels cover the shadow's.
    auto matrix = canvas.getTotalMatrix();
    bool aligned = matrix.isTranslate() && matrix.getTranslateX() == std::round(matrix.getTranslateX()) && matrix.getTranslateY() == std::round(matrix.getTranslateY());
    bool hasFourBytes = pixels.colorType() == kRGBA_8888_SkColorType || pixels.colorType() == kBGRA_8888_SkColorType;
    bool covers = aligned && hasFourBytes;

    float scaleX = 1;
    float scaleY = 1;
    SkBitmap opaque;
    CachedShadow::Measures measures { };
    Vector<uint8_t> blocks;
    bool cacheable = false;
    if (sigma > largeShadowSigma) {
        int width = std::max(1, static_cast<int>(std::ceil(image->width() * reducedShadowSigma / sigma)));
        int height = std::max(1, static_cast<int>(std::ceil(image->height() * reducedShadowSigma / sigma)));
        SkBitmap reduced;
        if (!reduced.tryAllocPixels(SkImageInfo::MakeA8(width, height)) || !opaque.tryAllocPixels(SkImageInfo::MakeA8(width, height)))
            return false;
        bool hasAlphaBytes = hasFourBytes && !pixels.isOpaque();
        if (hasAlphaBytes)
            reduceAlpha(static_cast<const uint8_t*>(pixels.addr()) + 3, pixels.rowBytes(), 4, image->width(), image->height(), reduced, opaque);
        else {
            SkBitmap alpha;
            if (!source.extractAlpha(&alpha))
                return false;
            reduceAlpha(alpha.getAddr8(0, 0), alpha.rowBytes(), 1, image->width(), image->height(), reduced, opaque);
        }
        if (covers) {
            measures = { width, height, image->width(), image->height(), resultSize.width(), resultSize.height(), sourcePosition.x(), sourcePosition.y(), sigma, position.x(), position.y(), color };
            blocks = shadowBlocks(reduced, opaque);
            IntPoint at;
            if (auto shadow = cachedShadow(measures, colorSpace.get(), blocks, at)) {
                canvas.drawImage(shadow, at.x(), at.y());
                return true;
            }
            cacheable = true;
        }
        source = reduced;
        scaleX = static_cast<float>(width) / image->width();
        scaleY = static_cast<float>(height) / image->height();
    }

    SkPaint blur;
    blur.setMaskFilter(SkMaskFilter::MakeBlur(kNormal_SkBlurStyle, sigma * std::min(scaleX, scaleY), false));
    SkBitmap mask;
    SkIPoint origin;
    if (!blur.getMaskFilter() || !source.extractAlpha(&mask, &blur, &origin))
        return false;

    FloatRect destination(position.x() + origin.x() / scaleX, position.y() + origin.y() / scaleY, mask.width() / scaleX, mask.height() / scaleY);
    auto bounds = enclosingIntRect(destination);
    if (aligned)
        bounds.intersect(IntRect({ }, resultSize));
    if (bounds.isEmpty())
        return true;

    // The shadow's pixel at every alpha, which Skia makes: in the result's
    // color space, premultiplied.
    std::array<uint8_t, 256> alphas;
    for (unsigned i = 0; i < alphas.size(); ++i)
        alphas[i] = i;
    std::array<SkPMColor, 256> colors;
    auto info = SkImageInfo::MakeN32Premul(256, 1, colorSpace);
    auto ramp = SkImages::RasterFromPixmapCopy(SkPixmap(SkImageInfo::MakeA8(256, 1), alphas.data(), alphas.size()));
    auto colorsSurface = SkSurfaces::WrapPixels(info, colors.data(), sizeof(colors));
    if (!ramp || !colorsSurface)
        return false;
    SkPaint tint;
    tint.setColor(color);
    tint.setBlendMode(SkBlendMode::kSrc);
    colorsSurface->getCanvas()->drawImage(ramp, 0, 0, { }, &tint);

    // Every pixel of the shadow is written, so its memory is not cleared first, as a bitmap's
    // own is.
    SkBitmap shadow;
    auto shadowInfo = info.makeWH(bounds.width(), bounds.height());
    size_t shadowBytes = shadowInfo.computeMinByteSize();
    void* shadowPixels = SkImageInfo::ByteSizeOverflowed(shadowBytes) ? nullptr : sk_malloc_canfail(shadowBytes);
    if (!shadowPixels || !shadow.installPixels(shadowInfo, shadowPixels, shadowInfo.minRowBytes(), [](void* pixels, void*) { sk_free(pixels); }, nullptr))
        return false;
    ShadowCover cover;
    if (covers) {
        cover.size = { image->width(), image->height() };
        cover.at = sourcePosition - toIntSize(bounds.location());
        if (!opaque.isNull())
            cover.opaque = &opaque;
        else
            cover.pixels = &pixels;
    }
    enlargeShadowMask(mask, shadow, scaleX, scaleY, FloatPoint(bounds.location()) - destination.location(), colors, cover);
    shadow.setImmutable();
    auto shadowImage = shadow.asImage();
    if (!shadowImage)
        return false;
    canvas.drawImage(shadowImage, bounds.x(), bounds.y());
    if (cacheable)
        cacheShadow(measures, WTF::move(colorSpace), WTF::move(blocks), shadowImage, bounds.location());
    return true;
}

} // namespace WebCore
