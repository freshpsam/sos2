#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <sos2.h>
#include <unordered_map>

namespace SOS2 {
// A rectangle of the surface's pixels, as SYS_SURFACE_PRESENT takes them.
using PixelDamage = user_surface_rect;

struct PixelDamageList {
    static constexpr unsigned limit = 12;
    PixelDamage rects[limit + 1]{};
    unsigned count = 0;
};

// The kernel's copy of the surface (user_start.surface), read-only: `height`
// rows `stride` pixels apart, the surface's row y at row (start + y) % height
// (the start row SYS_SURFACE_PRESENT returns).
struct PresentedRows {
    const uint32_t *pixels;
    unsigned stride, height, start;
    // Row (y - dy) of the surface, wrapping: for y below height and dy
    // within it, what a scroll by dy rows of the whole surface moves to y.
    const uint32_t *row(unsigned y, int dy = 0) const {
        ptrdiff_t at = ptrdiff_t(start) + ptrdiff_t(y) - dy, rows = height;
        if (at < 0) at += rows;
        else
            while (at >= rows) at -= rows;
        return pixels + at * ptrdiff_t(stride);
    }
};

// Numbers rows of `width` pixels, `stride` apart: rows that hold the same
// pixels get the same number in ids, one for each of `height` rows.
inline void rowIds(const uint32_t *pixels, unsigned stride, unsigned width, unsigned height,
                   uint32_t *ids) {
    std::unordered_multimap<uint64_t, unsigned> seen;
    uint32_t next = 0;
    for (unsigned y = 0; y < height; ++y) {
        const auto *row = pixels + size_t(y) * stride;
        uint64_t hash = 14695981039346656037ull;
        for (unsigned x = 0; x < width; ++x) hash = (hash ^ row[x]) * 1099511628211ull;
        auto [first, last] = seen.equal_range(hash);
        auto same = first;
        while (same != last &&
               std::memcmp(row, pixels + size_t(same->second) * stride, width * sizeof(*row)))
            ++same;
        if (same != last) ids[y] = ids[same->second];
        else {
            ids[y] = next++;
            seen.emplace(hash, y);
        }
    }
}

// Whether damage of `count` rectangles covering `area` pixels is drawn as its
// bounds of `boundsArea` pixels instead: every rectangle costs a render-tree
// walk, so more than 12 rectangles, or rectangles filling at least half their
// bounds, go as one. byDensity=false applies only the count.
inline bool coalesceDamage(size_t count, uint64_t area, uint64_t boundsArea,
                           bool byDensity = true) {
    return count > 12 || (byDensity && area * 2 >= boundsArea);
}

inline PixelDamage unite(PixelDamage a, PixelDamage b) {
    unsigned x = a.x < b.x ? a.x : b.x, y = a.y < b.y ? a.y : b.y;
    unsigned right = a.x + a.width > b.x + b.width ? a.x + a.width : b.x + b.width;
    unsigned bottom = a.y + a.height > b.y + b.height ? a.y + a.height : b.y + b.height;
    return {x, y, right - x, bottom - y};
}

// The pixels both hold, or none.
inline PixelDamage intersect(PixelDamage a, PixelDamage b) {
    unsigned x = a.x > b.x ? a.x : b.x, y = a.y > b.y ? a.y : b.y;
    unsigned right = a.x + a.width < b.x + b.width ? a.x + a.width : b.x + b.width;
    unsigned bottom = a.y + a.height < b.y + b.height ? a.y + a.height : b.y + b.height;
    if (x >= right || y >= bottom) return {};
    return {x, y, right - x, bottom - y};
}

// Adds a changed rectangle, extending the last one when it continues it
// downwards at the same columns. If the fixed budget fills, the least
// expensive pair merges: every changed pixel stays covered without heap
// allocation.
inline void appendPatch(PixelDamageList &result, PixelDamage r) {
    if (result.count) {
        auto &last = result.rects[result.count - 1];
        if (last.x == r.x && last.width == r.width && last.y + last.height == r.y) {
            last.height += r.height;
            return;
        }
    }
    result.rects[result.count++] = r;
    if (result.count <= PixelDamageList::limit) return;
    unsigned a = 0, b = 1;
    int64_t cost = INT64_MAX;
    for (unsigned i = 0; i < result.count; ++i)
        for (unsigned j = i + 1; j < result.count; ++j) {
            auto merged = unite(result.rects[i], result.rects[j]);
            int64_t extra = int64_t(merged.width) * merged.height -
                            int64_t(result.rects[i].width) * result.rects[i].height -
                            int64_t(result.rects[j].width) * result.rects[j].height;
            if (extra < cost) {
                a = i;
                b = j;
                cost = extra;
            }
        }
    result.rects[a] = unite(result.rects[a], result.rects[b]);
    for (unsigned i = b + 1; i < result.count; ++i) result.rects[i - 1] = result.rects[i];
    --result.count;
}

// Compare cached renderer memory, never the uncached physical framebuffer.
// Bounds come from the clipped WebKit paint rectangle. Exact comparisons avoid
// hash collisions; focus/visibility invalidations can repaint identical pixels.
// Pixel x, y of current, whose rows are presented's stride apart, is compared
// with presented's x - dx, y - dy (a scroll's).
inline PixelDamage changedPixels(const uint32_t *current, const PresentedRows &presented,
                                 PixelDamage paint, int dx = 0, int dy = 0) {
    PixelDamage result{};
    for (unsigned y = paint.y; y < paint.y + paint.height; ++y) {
        const auto *a = current + size_t(y) * presented.stride;
        const auto *b = presented.row(y, dy) - dx;
        if (!std::memcmp(a + paint.x, b + paint.x, paint.width * sizeof(*a))) continue;
        unsigned left = paint.x, right = paint.x + paint.width;
        while (a[left] == b[left]) ++left;
        while (a[right - 1] == b[right - 1]) --right;
        if (!result.width) result = {left, y, right - left, 1};
        else {
            unsigned end = result.x + result.width;
            if (right > end) end = right;
            if (left < result.x) result.x = left;
            result.width = end - result.x;
            result.height = y + 1 - result.y;
        }
    }
    return result;
}

// Scan in short bands so a scrollbar and an exposed strip do not force one
// full-viewport upload. A small isolated repaint retains its exact pixel
// bounds.
inline void appendChangedRegions(PixelDamageList &result, const uint32_t *current,
                                 const PresentedRows &presented, PixelDamage paint, int dx = 0,
                                 int dy = 0) {
    for (unsigned y = paint.y; y < paint.y + paint.height;) {
        unsigned height = paint.y + paint.height - y;
        if (height > 32) height = 32;
        auto r = changedPixels(current, presented, {paint.x, y, paint.width, height}, dx, dy);
        y += height;
        if (r.width) appendPatch(result, r);
    }
}
}
