#pragma once
#include <WebCore/IntPoint.h>
#include <memory>
#include <user_abi.h>
#include <wtf/MonotonicTime.h>

namespace WebCore {
class Page;
class PlatformWheelEvent;
struct PageConfiguration;
}

namespace SOS2 {
void configureInput(WebCore::PageConfiguration &);
// Puts the touch keyboard away once the page in front has no field in focus
// that asked for it: one that goes with its document or its window tells
// nobody. The main loop calls it every turn.
void settleKeyboard();

// A window's input (window.h): the card's events while it is in front.
class Input {
    WebCore::Page &page;
    bool down = false, tracking = false, scrolling = false, nativeDrag = false;
    // The finger as touch events (input.cpp): down since touchstart;
    // held, the page cancelled touchstart or a touchmove before the scroll,
    // which keeps the gesture from scrolling; cancelled, it cancelled
    // touchstart or touchend, which drops the tap's click.
    bool touching = false, touchHeld = false, touchCancelled = false;
    unsigned clicks = 0;
    MonotonicTime lastClick;
    // The press a held finger turns into a selection (Input::held), counted
    // so that a press that ended or moved on drops its turn; shared with the
    // timer, which outlives a window that closes.
    std::shared_ptr<unsigned> holdGeneration = std::make_shared<unsigned>(0);
    WebCore::IntPoint lastPoint, pointerPoint, pressPoint, dragPoint, touchPoint;
    void cancelPointer();
    void held();
    void countClick(const WebCore::IntPoint &);
    void wheel(const WebCore::PlatformWheelEvent &);
    void resizeViewport(int width, int height);
    enum class Touch { Start, Move, End, Cancel };
    bool touch(Touch, WebCore::IntPoint);

public:
    explicit Input(WebCore::Page &page) : page(page) { }

    // An event in the view's coordinates (panels/bar.h).
    void handle(const user_event &);
};
}
