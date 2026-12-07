#include "config.h"
#include "web_bar.h"
#include "web_browser.h"
#include <skia/core/SkCanvas.h>
#include <skia/core/SkPaint.h>
#include <sos2.h>

namespace SOS2 {

// The desktop's colours (kernel/protection/page_host.c): the band, a button
// and its mark, and both dimmed.
static constexpr SkColor band = 0xff17232c, face = 0xff31515c, mark = 0xfff1f5f6,
                         dimFace = 0xff22363f, dimMark = 0xffb9c9d0;

// Marks drawn as the desktop's text is: 2 by 2 pixel squares, a line one
// square thick.
static constexpr int iconSize = 9, iconScale = 2;
using Icon = const char *[iconSize];

static constexpr Icon backIcon = {
    "....X....", "...X.....", "..X......", ".X.......", "XXXXXXXXX",
    ".X.......", "..X......", "...X.....", "....X....",
};

static constexpr Icon refreshIcon = {
    "..XXXXX.X", ".X.....XX", "X.....XXX", "X........", "X........",
    "X.......X", "X.......X", ".X.....X.", "..XXXXX..",
};

static constexpr int buttonTop(int index) { return barGap + index * (barButton + barGap); }

unsigned viewWidth() {
    static const unsigned width = sos2_surface_width() - barWidth;
    return width;
}

SideBar::Button SideBar::buttonAt(int x, int y) {
    if (x < 0 || x >= barWidth) return Button::None;
    for (int index = 0; index < 2; ++index) {
        int top = buttonTop(index) - barGap / 2;
        if (y >= top && y < top + barButton + barGap) return index ? Button::Refresh : Button::Back;
    }
    return Button::None;
}

bool SideBar::route(user_event &event, WebCore::Page &page) {
    if (event.type == USER_EVENT_KEY) return true;
    if (event.type != USER_EVENT_POINTER) {
        // A wheel's place, or the surface's width in the others.
        if (event.type == USER_EVENT_WHEEL && event.x < barWidth) return false;
        if (event.type != USER_EVENT_WHEEL && event.type != USER_EVENT_SURFACE) m_held = false;
        event.x -= barWidth;
        return true;
    }
    bool pressed = event.flags & USER_EVENT_DOWN;
    if (event.flags & USER_EVENT_CANCEL) m_held = false;
    else if (pressed && event.code == 1) {
        m_held = event.x < barWidth;
        if (m_held) {
            m_press = buttonAt(event.x, event.y);
            if (m_press == Button::Back && !browserCanGoBack()) m_press = Button::None;
            if (m_press != Button::None) sos2_haptic_tap();
            event.flags = USER_EVENT_CANCEL;
        }
    } else if (m_held) {
        if (pressed) return false;
        m_held = false;
        if (m_press != Button::None && buttonAt(event.x, event.y) == m_press) {
            // The page that asked for the keyboard is about to go.
            sos2_surface_keyboard(false);
            if (m_press == Button::Back) browserBack(page);
            else browserReload(page);
        }
        return false;
    }
    event.x -= barWidth;
    return true;
}

bool SideBar::stale() const { return !m_drawn || m_back != browserCanGoBack(); }

static void drawButton(SkCanvas &canvas, int index, const Icon &icon, bool dim) {
    SkPaint paint;
    int left = (barWidth - barButton) / 2, top = buttonTop(index);
    paint.setColor(dim ? dimFace : face);
    canvas.drawIRect(SkIRect::MakeXYWH(left, top, barButton, barButton), paint);
    paint.setColor(dim ? dimMark : mark);
    int inset = (barButton - iconSize * iconScale) / 2;
    for (int row = 0; row < iconSize; ++row)
        for (int column = 0; column < iconSize; ++column)
            if (icon[row][column] == 'X')
                canvas.drawIRect(SkIRect::MakeXYWH(left + inset + column * iconScale,
                                                   top + inset + row * iconScale, iconScale,
                                                   iconScale),
                                 paint);
}

void SideBar::draw(SkCanvas &canvas, int height) {
    m_drawn = true;
    m_back = browserCanGoBack();
    SkPaint paint;
    paint.setColor(band);
    canvas.drawIRect(SkIRect::MakeWH(barWidth, height), paint);
    drawButton(canvas, 0, backIcon, !m_back);
    drawButton(canvas, 1, refreshIcon, false);
}

}
