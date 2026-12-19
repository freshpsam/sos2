#pragma once
// A web page's side bar: the left columns of the page's surface, the top
// bar's dark band turned on its side, with Back, Refresh and Copy. Back is
// dim while the page has no earlier address (web_browser.h), Copy while
// nothing is selected (a finger held on text selects it, web_input.cpp).
// Copy writes the system clipboard. Paste is on the keyboard. While a script
// or link's window (a popup, web_main.cpp) is open over the page, Switch and
// Close follow: Switch brings the next of the card's windows to the front,
// Close closes the popup in front, dim while the page itself is. The bar is this
// program's own: it draws it into every frame's surface, takes the taps on
// it, and lays the page out in the columns to its right, the page's view.
// The kernel knows none of it; it shows the surface's rows above the touch
// keyboard, which keeps the buttons in view.
#include <desktop_ui.h>
#include <skia/core/SkColor.h>
#include <user_abi.h>

class SkCanvas;
class SkPathBuilder;
struct SkIRect;

namespace WebCore {
class Page;
}

namespace SOS2 {
// The desktop's controls and colours, opaque on the Skia surface.
constexpr int barButton = CONTROL_HEIGHT, barGap = DESKTOP_GAP, barWidth = barButton + 2 * barGap;
constexpr SkColor barBand = 0xff000000 | DESKTOP_BACKGROUND, barFace = 0xff000000 | DESKTOP_BUTTON,
                  barMark = 0xff000000 | DESKTOP_TEXT, dimFace = 0xff000000 | DESKTOP_DISABLED,
                  dimMark = 0xff000000 | DESKTOP_MUTED;

// A button's mark in a grid of iconSize by iconSize squares, each
// DESKTOP_SCALE pixels a side: lines one square thick, as the desktop's
// text's strokes, through the squares' middles, and areas filled, added to
// the two paths. It is drawn at the surface's own pixels.
constexpr int iconSize = 9;
using Icon = void (*)(SkPathBuilder &lines, SkPathBuilder &areas);

// Draws a button: its face, and its mark in the middle.
void drawButton(SkCanvas &, const SkIRect &, Icon, SkColor face, SkColor mark);

// The view's width: the surface's without the bar, in CSS pixels; and the
// surface's own pixels the bar takes, those the view's CSS pixels leave
// (web_scale.h).
unsigned viewWidth();
unsigned barPixels();

// The card's windows (web_main.cpp): how many are open, the page and its
// popups; whether the one in front is a popup; and what Switch and Close do.
unsigned windowCount();
bool popupInFront();
void switchWindow();
void closePopupInFront();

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
    // Draws all the bar's columns, on a canvas scaled to CSS pixels.
    void draw(SkCanvas &, WebCore::Page &);

private:
    enum class Button { None, Back, Refresh, Copy, Switch, Close };
    static constexpr int buttons = 5;
    // Not shown, dim or available.
    enum class State : uint8_t { Hidden, Dim, Available };
    static Button buttonAt(int x, int y);
    static State state(Button, WebCore::Page &);

    bool m_held = false; // a press that began on the bar
    Button m_press = Button::None;
    bool m_drawn = false;
    State m_states[buttons] = {}; // as drawn
};
}
