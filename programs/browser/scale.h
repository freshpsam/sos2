#pragma once
// Pages at the screen's own resolution (kernel/desktop/page_host.c): a
// page's surface is S times the desktop's pixels a side, S the screen's rows
// over the desktop's, and at 1 (sos2.scale=1, or a screen 480 rows tall) the
// desktop's columns by USER_SURFACE_HEIGHT rows. The page lays out in the
// desktop's pixels, its CSS pixels, and draws S of the surface's pixels to
// each (WebCore's device scale factor). Input and the surface's events stay
// in the desktop's pixels.
#include <WebCore/IntRect.h>
#include <sos2.h>
#include <sos2/graphics.h>
#include <sos2/desktop_ui.h>
#include <cmath>
#include <wtf/MathExtras.h>

namespace SOS2 {

// The columns the side bar takes before the page's view (panels/bar.h).
constexpr int barWidth = CONTROL_HEIGHT + 2 * DESKTOP_GAP;

// The surface's pixels a side.
inline const int surfaceWidth = sos2_surface_width(), surfaceRows = sos2_surface_height();

// S: the surface's rows over USER_SURFACE_HEIGHT.
inline const float deviceScale =
    surfaceRows > int(USER_SURFACE_HEIGHT) ? float(surfaceRows) / USER_SURFACE_HEIGHT : 1;

// The surface pixel where a coordinate in the surface's pixels falls, rounded
// as Skia rounds a clip's edges.
inline int clipEdge(float pixels) { return int(std::floor(pixels + 0.5f)); }

// The view, the surface without the bar, in CSS pixels. The desktop's columns
// are the surface's pixels over S, rounded, as every program reckons them,
// which the kernel sizes surfaces to give exactly (composed_columns).
inline const WebCore::IntRect viewRect(
    0, 0, int(gfx_layout_columns(surfaceWidth, surfaceRows, USER_SURFACE_HEIGHT)) - barWidth,
    USER_SURFACE_HEIGHT);

// The view in the surface's pixels, from its own corner, and the pixels'
// columns before it, the bar's: those the view's CSS pixels leave.
inline const WebCore::IntRect viewPixels(0, 0, clipEdge(viewRect.width() * deviceScale),
                                         surfaceRows);
inline const int barPixels = surfaceWidth - viewPixels.width();

// The cells of a grid that cover a rectangle of another's, `times` over `over`
// as fine, its edges' partly covered ones too.
inline WebCore::IntRect covering(const WebCore::IntRect &rect, double times, double over) {
    int x0 = clampTo<int>(std::floor(rect.x() * times / over)),
        y0 = clampTo<int>(std::floor(rect.y() * times / over)),
        x1 = clampTo<int>(std::ceil(rect.maxX() * times / over)),
        y1 = clampTo<int>(std::ceil(rect.maxY() * times / over));
    return {x0, y0, clampTo<int>(int64_t(x1) - x0, 0), clampTo<int>(int64_t(y1) - y0, 0)};
}

// The pixels a CSS rectangle touches, its edges' partly covered ones too: what
// is drawn in the rectangle reaches them, as an anti-aliased edge does.
inline WebCore::IntRect gridPixels(const WebCore::IntRect &css) {
    return covering(css, deviceScale, 1);
}

// The CSS rectangle that covers pixels whole. A paint of it clipped to them
// draws each as a paint of everything does: one of a rectangle that covered
// an edge pixel in part would blend in what the pixel held before.
inline WebCore::IntRect gridArea(const WebCore::IntRect &pixels) {
    return covering(pixels, 1, deviceScale);
}

// The view's pixels a CSS rectangle of it touches.
inline WebCore::IntRect toViewPixels(const WebCore::IntRect &css) {
    return intersection(gridPixels(css), viewPixels);
}

// Whether a CSS distance is whole pixels: only then do moved pixels show
// what a paint at the new place would.
inline bool wholePixels(float css, int &pixels) {
    float exact = css * deviceScale;
    pixels = int(std::lround(exact));
    return std::fabs(exact - float(pixels)) < 0.01f;
}

// Whether a scroll's distance is whole pixels both ways, and they.
inline bool wholePixels(const WebCore::IntSize &css, WebCore::IntSize &pixels) {
    int dx, dy;
    bool whole = wholePixels(float(css.width()), dx) && wholePixels(float(css.height()), dy);
    pixels = {dx, dy};
    return whole;
}

// The smallest CSS step that is whole pixels: 1 at S 1, 2 at 1.5, 3 at 5/3,
// 4 at 2.25; 1 where none of the first eight is. Scrolling by such steps
// keeps scrolled pixels reusable and the page's edges on whole pixels.
inline const int scrollStep = [] {
    for (int step = 1, pixels; step <= 8; ++step)
        if (wholePixels(float(step), pixels)) return step;
    return 1;
}();

}
