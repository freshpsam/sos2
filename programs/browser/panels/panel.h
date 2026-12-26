#pragma once
// The browser's own panels over the page's whole view, as the side bar is
// its own (bar.h). WebCore asks the chrome client for them: a colour
// control's chooser (color.h), a text field's datalist suggestions
// (suggestions.h), a file control's chooser (files.h) and a script's dialogs
// (dialogs.h), whose kind the notifications' permission question is too. One
// shows at a time; a new one closes the one before, unanswered, and so does
// its page going on to another document.
// While a panel is open the page loop draws it in place of the page and
// gives it the view's pointer, key and wheel events; the page runs on,
// unseen, and shows again as it was when the panel closes.
#include "bar.h"
#include <WebCore/Document.h>
#include <skia/core/SkRect.h>
#include <user_abi.h>
#include <wtf/Function.h>
#include <wtf/WeakPtr.h>
#include <wtf/text/WTFString.h>

namespace WebCore {
class FontCascade;
class GraphicsContext;
}

// What the main loop does with the open panel.
namespace SOS2::Panel {
bool open();
// Whether it no longer looks as it was last drawn.
bool stale();
// Draws it over the view, width by height pixels from the canvas's origin:
// the rows in view, fewer while the touch keyboard is up.
void draw(SkCanvas &, int width, int height);
// A pointer, key or wheel event of the view's, in its coordinates.
void handle(const user_event &, int width, int height);
// Dismisses the open panel, if any.
void dismiss();
// Dismisses it once its document is no longer shown: the page went on, or its
// window closed. The main loop calls it every turn.
void settle();
}

// What the panels share.
namespace SOS2::Panel {
// Start level with Back on the side bar. Leave a group space between the
// list and the close button, and below the bottom row of actions.
constexpr int button = barButton, gap = barGap, margin = DESKTOP_MARGIN, space = DESKTOP_SPACE;

// Physical keys (user_abi.h).
constexpr uint32_t keyEscape = 1, keyBackspace = 14, keyEnter = 28, keyV = 47, keyPadEnter = 96,
                   keyUp = 103, keyDown = 108;

// What a point is on: an index, or one of these, the last a panel's own
// (the file chooser's Choose button, a prompt's field). Taps count up to
// half the gap around a target.
constexpr int panelTarget = -3, closeTarget = -2, noTarget = -1;

// Where a panel's rows end, left of the close button in the view's top right
// corner, and whether a point is on that button.
int contentRight(int width);
bool onCloseButton(int width, int x, int y);

// A panel's band and its close button, pressed or not.
void drawFrame(SkCanvas &, int width, int height, bool closing);

// The list's rows: a button's height with a gap below, the text in the
// side bar's mark colour (a label dimmer). A dialog's field and buttons are a
// row high, its message in lines a little taller than the font.
constexpr int rowPitch = button + gap, textInset = DESKTOP_INSET;
// DejaVu Sans at 20 px has the desktop's text's capital height at
// DESKTOP_SCALE, about 14.6 px.
constexpr float fontSize = 20;
constexpr int lineHeight = int(fontSize) + gap;
constexpr SkColor labelMark = dimMark;

const WebCore::FontCascade &listFont();

// Where a line of the list's font sits in a rectangle: its baseline, the
// text centred between the rectangle's top and bottom.
float baseline(const SkIRect &);
void drawText(WebCore::GraphicsContext &, const String &, float x, float y, SkColor);

// Make a standard button wider only when the label needs it.
int textButtonWidth(const String &label);
// Its face and the word on it, their colours swapped while it is pressed,
// dim while it does nothing.
void drawTextButton(SkCanvas &, WebCore::GraphicsContext &, const SkIRect &, const String &label,
                    bool pressed, bool enabled = true);

// The panel open now, if any. Its picker keeps itself while it is.
class PanelView;
extern PanelView *openPanel;
// Whether it no longer looks as it was last drawn.
extern bool panelChanged;

// What a point of a panel is on.
using TargetAt = Function<int(int x, int y)>;

class PanelView {
public:
    virtual void draw(SkCanvas &, int width, int height) = 0;
    virtual void handle(const user_event &, int width, int height) = 0;
    // Another panel takes its place, or its document went.
    virtual void dismiss() = 0;

    bool orphaned() const { return m_hasDocument && !(m_document && m_document->isFullyActive()); }

protected:
    virtual ~PanelView() = default;

    bool isOpen() const { return openPanel == this; }

    // For a document, or the page in front's where the control does not say.
    void becomeOpen(WebCore::Document * = nullptr);

    // What a press is on, in a panel without a list (RowList).
    int m_pressed = noTarget;

    void press(int target);
    // Follows a press: what a tap took once let go, or noTarget.
    int tapped(const user_event &, const TargetAt &);

private:
    WeakPtr<WebCore::Document, WebCore::WeakPtrImplWithEventTargetData> m_document;
    bool m_hasDocument = false;
};

// Rows a button high in an area of a panel, dragged or wheeled to scroll and
// walked with the arrows: the suggestions' and the file chooser's. Its panel
// draws what each row says, and acts on the row a tap or Enter takes.
class RowList {
public:
    // New rows, from the top. One active starts the arrows from it, and is
    // brought into view when drawn.
    void reset(int count, int active = noTarget);
    // The rows changed in place: the list stays where it is.
    void update(int count);

    // A row's index, closeTarget, another of the panel's targets or
    // noTarget: what a press is on.
    int pressed() const { return m_pressed; }

    // Where the rows end in an area, for what goes after them.
    int bottom(const SkIRect &area) const { return area.top() + m_count * rowPitch - m_offset; }

    // Draws the rows in view, each with drawRow over its face, and, when
    // there are more than the area holds, where they are: a thumb in the
    // margin right of it.
    using DrawRow = Function<void(WebCore::GraphicsContext &, const SkIRect &row, int index,
                                  bool pressed)>;
    void draw(SkCanvas &, const SkIRect &area, const DrawRow &drawRow);

    // A key, wheel or pointer event: what a tap or Enter took (a row, or
    // what a point outside the rows is on), closeTarget for Escape, else
    // noTarget.
    int handle(const user_event &, const SkIRect &area, const TargetAt &);

private:
    SkIRect rowRect(const SkIRect &area, int index) const;
    int maxOffset(const SkIRect &area) const;
    void press(int target);
    void scrollTo(int offset, const SkIRect &area);
    void step(int by, const SkIRect &area);
    void reveal(const SkIRect &area);

    int m_count = 0;
    int m_offset = 0; // how far the rows are scrolled up
    // What a press is on, and the row the arrows are on.
    int m_pressed = noTarget, m_active = noTarget;
    // A press being followed, where it began and the offset then, and
    // whether it drags the list.
    bool m_tracking = false, m_dragging = false;
    int m_pressY = 0, m_pressOffset = 0;
    bool m_reveal = false;
};
}
