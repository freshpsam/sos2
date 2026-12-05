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
// rectangle. The caller repaints rect minus the returned destination. Row
// order plus memmove handles overlap in either axis without a scratch image.
// The image's rows are `stride` pixels apart.
inline PixelDamage scrollPixels(uint32_t *pixels, unsigned stride, unsigned width, unsigned height,
                                PixelDamage rect, int dx, int dy) {
    auto destination = pixels ? scrollDestination(width, height, rect, dx, dy) : PixelDamage{};
    if (!destination.width) return {};
    unsigned sx = destination.x - (dx > 0 ? unsigned(dx) : 0) + (dx < 0 ? unsigned(-dx) : 0);
    unsigned sy = destination.y - (dy > 0 ? unsigned(dy) : 0) + (dy < 0 ? unsigned(-dy) : 0);
    if (dy && destination.width == stride) {
        // Vertical scrolling of whole contiguous rows is one overlapping move.
        std::memmove(pixels + destination.y * stride, pixels + sy * stride,
                     size_t(destination.height) * stride * sizeof(*pixels));
    } else if (dx || dy)
        for (unsigned i = 0; i < destination.height; ++i) {
            unsigned row = dy > 0 ? destination.height - 1 - i : i;
            std::memmove(pixels + (destination.y + row) * stride + destination.x,
                         pixels + (sy + row) * stride + sx, destination.width * sizeof(*pixels));
        }
    return destination;
}
}
