#pragma once
// Which of the surface's pixels a frame changed, against the kernel's copy of
// it (user_start.surface), and what a scroll moves. Rectangles are in the
// pixels of the image compared.
#include <WebCore/Region.h>
#include <cstring>
#include <sos2.h>
#include <unordered_map>
#include <vector>

namespace SOS2 {
using WebCore::IntRect, WebCore::IntSize, WebCore::Region;

// The rectangles a frame presents, as many as SYS_SURFACE_PRESENT takes.
struct Patches {
    static constexpr unsigned limit = USER_SURFACE_RECT_MAX;
    IntRect rects[limit + 1];
    unsigned count = 0;
};

// The kernel's copy, read-only: `height` rows `stride` pixels apart, the
// surface's row y at row (start + y) % height (the start row
// SYS_SURFACE_PRESENT returns).
struct PresentedRows {
    const uint32_t *pixels;
    int stride, height, start;
    // Row (y - dy) of the surface, wrapping: for y below height and dy
    // within it, what a scroll by dy rows of the whole surface moves to y.
    const uint32_t *row(int y, int dy = 0) const {
        return pixels + size_t((start + y - dy + height) % height) * stride;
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

// Damage becomes its bounds where that is less work: every rectangle costs a
// render-tree walk, so more than 12, or rectangles filling at least half
// their bounds, are drawn as one. byDensity=false applies only the count.
inline void coalesce(Region &damage, bool byDensity = true) {
    auto bounds = damage.bounds();
    if (damage.rects().size() > 12 ||
        (byDensity && damage.totalArea() * 2 >= bounds.size().unclampedArea()))
        damage = Region(bounds);
}

// Adds a changed rectangle, extending the last one when it continues it
// downwards at the same columns. If the fixed budget fills, the least
// expensive pair merges: every changed pixel stays covered.
inline void appendPatch(Patches &result, const IntRect &r) {
    auto *rects = result.rects;
    if (result.count) {
        auto &last = rects[result.count - 1];
        if (last.x() == r.x() && last.width() == r.width() && last.maxY() == r.y())
            return last.unite(r);
    }
    rects[result.count++] = r;
    if (result.count <= Patches::limit) return;
    auto area = [](const IntRect &r) { return int64_t(r.width()) * r.height(); };
    unsigned a = 0, b = 1;
    int64_t cost = INT64_MAX;
    for (unsigned i = 0; i < result.count; ++i)
        for (unsigned j = i + 1; j < result.count; ++j) {
            int64_t extra = area(unionRect(rects[i], rects[j])) - area(rects[i]) - area(rects[j]);
            if (extra >= cost) continue;
            a = i;
            b = j;
            cost = extra;
        }
    rects[a].unite(rects[b]);
    for (unsigned i = b + 1; i < result.count; ++i) rects[i - 1] = rects[i];
    --result.count;
}

// The changed regions of `region` in current, whose rows are presented's
// stride apart: each pixel is compared with presented's from `delta` before (a
// scroll's). In short bands, so that a scrollbar and an exposed strip do not
// force one full-viewport upload; a small isolated repaint keeps its exact
// bounds.
inline void appendChanged(Patches &result, const uint32_t *current, const PresentedRows &presented,
                          const Region &region, const IntSize &delta = {}) {
    for (const auto &rect : region.rects())
        for (int top = rect.y(); top < rect.maxY(); top += 32) {
            IntRect changed;
            for (int y = top; y < std::min(top + 32, rect.maxY()); ++y) {
                const auto *a = current + size_t(y) * presented.stride;
                const auto *b = presented.row(y, delta.height()) - delta.width();
                int left = rect.x(), right = rect.maxX();
                if (!std::memcmp(a + left, b + left, rect.width() * sizeof(*a))) continue;
                while (a[left] == b[left]) ++left;
                while (a[right - 1] == b[right - 1]) --right;
                changed.unite({left, y, right - left, 1});
            }
            if (!changed.isEmpty()) appendPatch(result, changed);
        }
}

// The pixels of a scroll whose source and destination both lie inside its
// rectangle: their destination, or none.
inline IntRect scrollDestination(const IntRect &rect, const IntSize &delta) {
    return intersection(rect, IntRect(rect.location() + delta, rect.size()));
}

// Moves an image's pixels that stay in it, row by row in the order that reads
// each before it is written. Its rows are its width apart.
inline void scrollPixels(uint32_t *pixels, const IntSize &size, const IntSize &delta) {
    auto to = scrollDestination(IntRect({}, size), delta);
    for (int i = 0; i < to.height(); ++i) {
        int y = delta.height() > 0 ? to.maxY() - 1 - i : to.y() + i;
        auto *row = pixels + size_t(y) * size.width() + to.x();
        std::memmove(row, row - ptrdiff_t(delta.height()) * size.width() - delta.width(),
                     to.width() * sizeof(*row));
    }
}

// Gives `region` of current presented's pixels from `delta` before.
inline void restorePixels(uint32_t *current, const PresentedRows &presented, const Region &region,
                          const IntSize &delta = {}) {
    for (const auto &rect : region.rects())
        for (int y = rect.y(); y < rect.maxY(); ++y)
            std::memcpy(current + size_t(y) * presented.stride + rect.x(),
                        presented.row(y, delta.height()) - delta.width() + rect.x(),
                        rect.width() * sizeof(*current));
}

// The rows of a side bar, in the columns from `left` to 0, that a scroll of the
// whole surface by dy rows changes, from its rows' rowIds: each row then holds
// the one dy rows from it, as the kernel's copy had the bar's.
inline void appendChangedRows(Patches &result, const std::vector<uint32_t> &ids, int left, int dy) {
    int height = ids.size();
    for (int y = 0; y < height; ++y)
        if (ids[y] != ids[(y - dy + height) % height]) appendPatch(result, {left, y, -left, 1});
}
}
