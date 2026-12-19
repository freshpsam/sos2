#pragma once
#include "web_damage.h"

namespace SOS2 {
// The pixels of a scroll whose source and destination both lie inside the
// scroll rectangle, in an image of width by height: their destination, or
// nothing if no pixel stays inside.
inline PixelDamage scrollDestination(unsigned width, unsigned height, PixelDamage rect, int dx,
                                     int dy) {
    if (!rect.width || !rect.height || rect.x >= width || rect.y >= height ||
        rect.width > width - rect.x || rect.height > height - rect.y ||
        int64_t(dx) >= rect.width || int64_t(dx) <= -int64_t(rect.width) ||
        int64_t(dy) >= rect.height || int64_t(dy) <= -int64_t(rect.height))
        return {};
    unsigned ax = dx < 0 ? unsigned(-dx) : unsigned(dx), ay = dy < 0 ? unsigned(-dy) : unsigned(dy);
    return {rect.x + (dx > 0 ? ax : 0), rect.y + (dy > 0 ? ay : 0), rect.width - ax,
            rect.height - ay};
}

// Move only pixels whose source and destination both lie inside the scroll
// rectangle (scrollDestination). Rows go in the order that reads each before
// it is written; a vertical scroll's never overlap, so each is copied, and a
// horizontal one's are moved. The image's rows are `stride` pixels apart.
inline void scrollPixels(uint32_t *pixels, unsigned stride, unsigned width, unsigned height,
                         PixelDamage rect, int dx, int dy) {
    auto destination = pixels ? scrollDestination(width, height, rect, dx, dy) : PixelDamage{};
    if (!destination.width) return;
    unsigned sx = destination.x - (dx > 0 ? unsigned(dx) : 0) + (dx < 0 ? unsigned(-dx) : 0);
    unsigned sy = destination.y - (dy > 0 ? unsigned(dy) : 0) + (dy < 0 ? unsigned(-dy) : 0);
    for (unsigned i = 0; i < destination.height && (dx || dy); ++i) {
        unsigned row = dy > 0 ? destination.height - 1 - i : i;
        auto *to = pixels + (destination.y + row) * stride + destination.x;
        const auto *from = pixels + (sy + row) * stride + sx;
        if (dy) std::memcpy(to, from, destination.width * sizeof(*pixels));
        else std::memmove(to, from, destination.width * sizeof(*pixels));
    }
}

// Gives `rect` of current, whose rows are presented's stride apart, what a
// scroll by dx, dy leaves there in presented: in `moved` (its
// scrollDestination, empty for none) the pixels from dx, dy before,
// elsewhere presented's own.
inline void restorePixels(uint32_t *current, const PresentedRows &presented, PixelDamage rect,
                          PixelDamage moved, int dx, int dy) {
    auto in = intersect(rect, moved);
    unsigned right = rect.x + rect.width, inRight = in.x + in.width;
    for (unsigned y = rect.y; y < rect.y + rect.height; ++y) {
        auto *to = current + size_t(y) * presented.stride;
        const auto *from = presented.row(y);
        if (y < in.y || y >= in.y + in.height) {
            std::memcpy(to + rect.x, from + rect.x, rect.width * sizeof(*to));
            continue;
        }
        std::memcpy(to + rect.x, from + rect.x, (in.x - rect.x) * sizeof(*to));
        std::memcpy(to + in.x, presented.row(y, dy) - dx + in.x, in.width * sizeof(*to));
        std::memcpy(to + inRight, from + inRight, (right - inRight) * sizeof(*to));
    }
}

// The changed regions of `paint` in current against presented as a scroll
// by dx, dy that copies leaves it: in `moved`, the pixels it took there (its
// scrollDestination, empty for none), elsewhere presented's own.
inline void appendChangedAfterScroll(PixelDamageList &result, const uint32_t *current,
                                     const PresentedRows &presented, PixelDamage paint,
                                     PixelDamage moved, int dx, int dy) {
    auto in = intersect(paint, moved);
    if (!in.width) {
        appendChangedRegions(result, current, presented, paint);
        return;
    }
    appendChangedRegions(result, current, presented, in, dx, dy);
    // The rest: the rows above and below, then the columns either side.
    unsigned right = paint.x + paint.width, bottom = paint.y + paint.height,
             inRight = in.x + in.width, inBottom = in.y + in.height;
    PixelDamage rest[] = {{paint.x, paint.y, paint.width, in.y - paint.y},
                          {paint.x, inBottom, paint.width, bottom - inBottom},
                          {paint.x, in.y, in.x - paint.x, in.height},
                          {inRight, in.y, right - inRight, in.height}};
    for (auto r : rest)
        if (r.width && r.height) appendChangedRegions(result, current, presented, r);
}

// A scroll of the whole surface by dy rows leaves the kernel's copy with each
// row holding the one dy rows from it and the rows it uncovers those it pushed
// out (user_abi.h): what was painted is compared where it moved, at dy
// (appendChangedRegions), and this compares what else it may change, of a
// surface `width` pixels wide from column `left` on: the rows it uncovers, and
// beside `moved` (the scrollDestination of a scroll of every row, in the
// surface's columns) the columns whose pixels stayed where they were, a
// scrollbar's. The columns before `left` are a side bar's
// (appendChangedRowsAfterRotation).
inline void appendChangedAfterRotationRest(PixelDamageList &result, const uint32_t *current,
                                           const PresentedRows &presented, unsigned left,
                                           unsigned width, PixelDamage moved, int dy) {
    unsigned uncovered = presented.height - moved.height, right = moved.x + moved.width;
    appendChangedRegions(result, current, presented,
                         {left, moved.y ? 0 : moved.height, width - left, uncovered}, 0, dy);
    if (moved.x > left)
        appendChangedRegions(result, current, presented,
                             {left, moved.y, moved.x - left, moved.height}, 0, dy);
    if (right < width)
        appendChangedRegions(result, current, presented,
                             {right, moved.y, width - right, moved.height}, 0, dy);
}

// The rows of a side bar, its first `width` columns, that such a scroll
// changes, from its rows' rowIds: each row then holds the one dy rows from
// it, as the kernel's copy had the bar's.
inline void appendChangedRowsAfterRotation(PixelDamageList &result, const uint32_t *ids,
                                           unsigned height, unsigned width, int dy) {
    auto changed = [&](unsigned y) {
        ptrdiff_t from = ptrdiff_t(y) - dy;
        if (from < 0) from += height;
        else if (from >= ptrdiff_t(height)) from -= height;
        return ids[y] != ids[from];
    };
    for (unsigned y = 0; width && y < height;) {
        if (!changed(y)) {
            ++y;
            continue;
        }
        unsigned top = y;
        while (y < height && changed(y)) ++y;
        appendPatch(result, {0, top, width, y - top});
    }
}
}
