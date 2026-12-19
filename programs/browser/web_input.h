#pragma once
#include <WebCore/IntPoint.h>
#include <memory>
#include <user_abi.h>

namespace WebCore {
class Page;
struct PageConfiguration;
}

namespace SOS2 {
void configureInput(WebCore::PageConfiguration &);
// The character a key types on the US layout, or none: Shift picks a key's
// upper character, and Caps Lock shifts letters alone.
char typedCharacter(const user_event &);

// A window's input (web_main.cpp): the card's events while it is in front.
class Input {
    WebCore::Page &page;
    bool down = false, focused = false, tracking = false, scrolling = false, nativeDrag = false;
    // The finger as touch events (web_input.cpp): down since touchstart;
    // held, the page cancelled touchstart or a touchmove before the scroll,
    // which keeps the gesture from scrolling; cancelled, it cancelled
    // touchstart or touchend, which drops the tap's click.
    bool touching = false, touchHeld = false, touchCancelled = false;
    unsigned clicks = 0;
    double lastClick = 0;
    // The press a held finger turns into a selection (Input::held), counted
    // so that a press that ended or moved on drops its turn; shared with the
    // timer, which outlives a window that closes.
    std::shared_ptr<unsigned> holdGeneration = std::make_shared<unsigned>(0);
    int viewportHeight; // the frame view's height: the view's, or above the keyboard
    WebCore::IntPoint lastPoint, pointerPoint, pressPoint, dragPoint, touchPoint;
    void cancelPointer();
    void held();
    void resizeViewport(int width, int height);
    enum class Touch { Start, Move, End, Cancel };
    bool touch(Touch, WebCore::IntPoint);

public:
    explicit Input(WebCore::Page &);

    // An event in the view's coordinates (web_bar.h).
    void handle(const user_event &);
};
}
