#pragma once
// Pages at the screen's own resolution (kernel/protection/page_host.c): a
// page's surface is S times the desktop's pixels a side, S the screen's rows
// over the desktop's, and at 1 (sos2.scale=1, or a screen 480 rows tall) the
// desktop's columns by USER_SURFACE_HEIGHT rows. The page lays out in the
// desktop's pixels, its CSS pixels, and draws S of the surface's pixels to
// each (WebCore's device scale factor). Input and the surface's events stay
// in the desktop's pixels.
#include <WebCore/IntRect.h>
#include <sos2.h>
#include <sos2/graphics.h>
#include <algorithm>
#include <cmath>
#include <limits>

namespace SOS2 {

// The surface's pixels a side.
inline unsigned surfacePixelsWide() { return sos2_surface_width(); }

inline unsigned surfacePixelsTall() { return sos2_surface_height(); }

// S: the surface's rows over USER_SURFACE_HEIGHT.
inline float deviceScale() {
    static const float scale = surfacePixelsTall() > USER_SURFACE_HEIGHT
                                   ? float(surfacePixelsTall()) / USER_SURFACE_HEIGHT
                                   : 1;
    return scale;
}

// The desktop's columns, the surface's width in CSS pixels: its pixels over
// S, rounded, as every program reckons them, which the kernel sizes surfaces
// to give exactly (composed_columns).
inline unsigned surfaceColumns() {
    static const unsigned columns =
        gfx_layout_columns(surfacePixelsWide(), surfacePixelsTall(), USER_SURFACE_HEIGHT);
    return columns;
}

// The surface pixel where a coordinate in the surface's pixels falls, rounded
// as Skia rounds a clip's edges.
inline int clipEdge(float pixels) { return int(std::floor(pixels + 0.5f)); }

// The same for a CSS coordinate: CSS rectangles that meet share their edge's
// pixels' column.
inline int deviceEdge(float css) { return clipEdge(css * deviceScale()); }

inline int clampGrid(double v) {
    if (!std::isfinite(v)) return 0;
    return int(std::clamp<double>(v, double(std::numeric_limits<int>::min()),
                                  double(std::numeric_limits<int>::max())));
}

inline int clampSpan(int a, int b) {
    int64_t span = int64_t(b) - int64_t(a);
    return int(std::clamp<int64_t>(span, 0, std::numeric_limits<int>::max()));
}

// The pixels a CSS rectangle touches, its edges' partly covered ones too: what
// is drawn in the rectangle reaches them, as an anti-aliased edge does.
inline WebCore::IntRect gridPixels(const WebCore::IntRect &css) {
    float s = deviceScale();
    if (s == 1) return css;
    double scale = double(s);
    int x0 = clampGrid(std::floor(double(css.x()) * scale)),
        y0 = clampGrid(std::floor(double(css.y()) * scale)),
        x1 = clampGrid(std::ceil(double(css.maxX()) * scale)),
        y1 = clampGrid(std::ceil(double(css.maxY()) * scale));
    return {x0, y0, clampSpan(x0, x1), clampSpan(y0, y1)};
}

// The CSS rectangle that covers pixels whole. A paint of it clipped to them
// draws each as a paint of everything does: one of a rectangle that covered
// an edge pixel in part would blend in what the pixel held before.
inline WebCore::IntRect gridArea(const WebCore::IntRect &pixels) {
    float s = deviceScale();
    if (s == 1) return pixels;
    double scale = double(s);
    int x0 = clampGrid(std::floor(double(pixels.x()) / scale)),
        y0 = clampGrid(std::floor(double(pixels.y()) / scale)),
        x1 = clampGrid(std::ceil(double(pixels.maxX()) / scale)),
        y1 = clampGrid(std::ceil(double(pixels.maxY()) / scale));
    return {x0, y0, clampSpan(x0, x1), clampSpan(y0, y1)};
}

// The pixels a CSS rectangle touches, within width by height pixels.
inline WebCore::IntRect deviceRect(const WebCore::IntRect &css, int width, int height) {
    auto pixels = gridPixels(css);
    pixels.intersect({0, 0, width, height});
    return pixels;
}

// Whether a CSS distance is whole pixels: only then do moved pixels show
// what a paint at the new place would.
inline bool wholePixels(float css, int &pixels) {
    float exact = css * deviceScale();
    pixels = int(std::lround(exact));
    return std::fabs(exact - float(pixels)) < 0.01f;
}

// Whether a scroll's distance is whole pixels both ways, and they.
inline bool wholePixels(const WebCore::IntSize &css, int &dx, int &dy) {
    return wholePixels(float(css.width()), dx) && wholePixels(float(css.height()), dy);
}

// The smallest CSS step that is whole pixels: 1 at S 1, 2 at 1.5, 3 at 5/3,
// 4 at 2.25; 1 where none of the first eight is. Scrolling by such steps
// keeps scrolled pixels reusable and the page's edges on whole pixels.
inline int scrollStep() {
    static const int step = [] {
        for (int step = 1; step <= 8; ++step) {
            int pixels;
            if (wholePixels(float(step), pixels)) return step;
        }
        return 1;
    }();
    return step;
}

}
