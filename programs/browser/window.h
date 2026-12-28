#pragma once
#include "compositor.h"
#include "input.h"
#include <WebCore/Page.h>
#include <WebCore/SandboxFlags.h>
#include <user_abi.h>
#include <wtf/Vector.h>
#include <wtf/WeakPtr.h>

namespace WebCore {
class LocalFrame;
}

namespace SOS2 {
class View;

// A window of the card, the desktop's page that this process shows: the
// page it opened with, or a popup that one of its windows opened with an
// opener (window.open, or a link's or form's named target or rel=opener),
// shown over it in the same view. The window in front paints into the
// view; the others go on running behind it, visible to WebKit while the
// card is on screen, and paint whole once they come to the front again. The
// side bar switches between them and closes popups (panels/bar.h). A window
// opened without an opener is a new page of the desktop's instead
// (browserOpen), except in the test runner (createWindow).
struct Window {
    // Before the page: layers keep pointers to their compositor until destroyed.
    LayerCompositor compositor;
    RefPtr<WebCore::Page> page;
    std::unique_ptr<Input> input;
    // A popup's opener while it is open, which comes to the front when the
    // popup closes.
    Window *opener = nullptr;
    // The page, once closed, until WebKit lets it go (reapWindows).
    WeakPtr<WebCore::Page> closedPage;
    // Whether a rendering update is due, and whether the page finished
    // loading once.
    bool updatePending = true, painted = false;
    bool popup = false, closing = false;
};

// The card's open windows in the order they opened, its own page first.
// Never destroyed: pages are not torn down as the process ends.
extern Vector<std::unique_ptr<Window>> &windows;
// The one in front, which the main loop paints and gives the focus. Never
// one that is closing.
extern Window *front;

// The page in front, once there is one; how many windows are open, the page
// and its popups; whether the one in front is a popup; and what the side
// bar's Switch and Close do.
WebCore::Page *pageInFront();
unsigned windowCount();
bool popupInFront();
void switchWindow();
void closePopupInFront();

// The desktop's focus and surface events, which every window takes.
void focusWindows(const user_event &);
void resizeWindows(const user_event &);
// The rows a panel is drawn on: those in view, fewer while the touch keyboard
// is up (the view's own height, input.cpp).
int rowsInView();

// A window and its page: the card's own, or a popup with its opener's frame
// (createWindow), named as its script or link named it, under the opener's
// sandbox when that passes to it.
Window &openWindow(View &, WebCore::LocalFrame *opener, const WTF::String &name,
                   WebCore::SandboxFlags);
// Lets closed popups go. The main loop calls it every turn, and then
// showFront: the window that came to the front shows in the view.
void reapWindows(View &);
void showFront(View &);
}
