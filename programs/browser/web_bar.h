#pragma once
// A web page's side bar: the left columns of the page's surface, the top
// bar's dark band turned on its side, with four square buttons from the top,
// Back, Refresh, Copy and Paste. Back is dim while the page has no earlier
// address (web_browser.h), Copy while nothing is selected (a finger held on
// text selects it, web_input.cpp), Paste outside a field. Copy and Paste
// use the system's clipboard, which pages and apps share. The bar is this
// program's own: it draws it into every frame's surface, takes the taps on
// it, and lays the page out in the columns to its right, the page's view.
// The kernel knows none of it; it shows the surface's rows above the touch
// keyboard, which keeps the buttons in view.
#include <skia/core/SkColor.h>
#include <user_abi.h>

class SkCanvas;
struct SkIRect;

namespace WebCore {
class Page;
}

namespace SOS2 {
// The top bar's measures: a 36-pixel control, 6 pixels from the band's edges
// and from the next control.
constexpr int barWidth = 48, barButton = 36, barGap = 6;

// The desktop's colours (kernel/protection/page_host.c): the band, a button
// and its mark.
constexpr SkColor barBand = 0xff17232c, barFace = 0xff31515c, barMark = 0xfff1f5f6;
// A dimmed button's: one that does nothing yet.
constexpr SkColor dimFace = 0xff22363f, dimMark = 0xffb9c9d0;

// A button's mark, 'X' where a square goes: drawn as the desktop's text is,
// in 2 by 2 pixel squares, a line one square thick.
constexpr int iconSize = 9;
using Icon = const char *[iconSize];

// Draws a button: its face, and its mark in the middle.
void drawButton(SkCanvas &, const SkIRect &, const Icon &, SkColor face, SkColor mark);

// The view's width: the surface's without the bar.
unsigned viewWidth();

class SideBar {
public:
    // Makes an event of the surface the view's: its place, or the size it
    // tells, moves left by the bar's width. False for an event the page
    // must not see. A press on the bar ends any gesture in the page (the
    // page gets it as a cancelled pointer) and belongs to the bar until it
    // is released; the button acts when the release is still on it, as the
    // top bar's buttons do, and its taps count up to half the gap around it
    // and across the bar's width. Anything else that crosses the bar's
    // columns, a drag that began in the page or a mouse on its way, stays
    // the page's.
    bool route(user_event &, WebCore::Page &);

    // Whether the bar no longer looks as it was last drawn.
    bool stale(WebCore::Page &) const;
    // Draws the bar's columns, `height` rows of them, in the surface's own
    // coordinates.
    void draw(SkCanvas &, int height, WebCore::Page &);

private:
    enum class Button { None, Back, Refresh, Copy, Paste };
    static constexpr int buttons = 4;
    static Button buttonAt(int x, int y);
    static bool available(Button, WebCore::Page &);

    bool m_held = false; // a press that began on the bar
    Button m_press = Button::None;
    bool m_drawn = false;
    bool m_available[buttons] = {}; // as drawn
};
}
