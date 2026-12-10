#include "config.h"
#include "web_bar.h"
#include "web_browser.h"
#include <WebCore/Document.h>
#include <WebCore/Editor.h>
#include <WebCore/FocusController.h>
#include <WebCore/LocalFrame.h>
#include <WebCore/LocalFrameInlines.h>
#include <WebCore/Page.h>
#include <skia/core/SkCanvas.h>
#include <skia/core/SkPaint.h>
#include <sos2.h>

namespace SOS2 {

static constexpr int iconScale = 2;

static constexpr Icon backIcon = {
    "....X....", "...X.....", "..X......", ".X.......", "XXXXXXXXX",
    ".X.......", "..X......", "...X.....", "....X....",
};

static constexpr Icon refreshIcon = {
    "..XXXXX.X", ".X.....XX", "X.....XXX", "X........", "X........",
    "X.......X", "X.......X", ".X.....X.", "..XXXXX..",
};

// Two sheets, one over the other.
static constexpr Icon copyIcon = {
    "XXXXXX...", "X....X...", "X..XXXXXX", "X..X....X", "X..X....X",
    "XXXX....X", "...X....X", "...X....X", "...XXXXXX",
};

// A clipboard and its clip.
static constexpr Icon pasteIcon = {
    "...XXX...", "XXXX.XXXX", "X.......X", "X.XXXXX.X", "X.......X",
    "X.XXXXX.X", "X.......X", "X.XXX...X", "XXXXXXXXX",
};

static const Icon *const icons[] = {&backIcon, &refreshIcon, &copyIcon, &pasteIcon};

static constexpr int buttonTop(int index) { return barGap + index * (barButton + barGap); }

unsigned viewWidth() {
    static const unsigned width = sos2_surface_width() - barWidth;
    return width;
}

SideBar::Button SideBar::buttonAt(int x, int y) {
    if (x < 0 || x >= barWidth) return Button::None;
    for (int index = 0; index < buttons; ++index) {
        int top = buttonTop(index) - barGap / 2;
        if (y >= top && y < top + barButton + barGap) return Button(index + 1);
    }
    return Button::None;
}

// Copy and Paste act where the keyboard would: the focused frame.
bool SideBar::available(Button button, WebCore::Page &page) {
    RefPtr frame = page.focusController().focusedOrMainFrame();
    switch (button) {
        case Button::Back: return browserCanGoBack();
        case Button::Refresh: return true;
        case Button::Copy: return frame && frame->editor().canCopy();
        case Button::Paste: return frame && frame->editor().canEdit();
        case Button::None: break;
    }
    return false;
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
            if (!available(m_press, page)) m_press = Button::None;
            if (m_press != Button::None) sos2_haptic_tap();
            event.flags = USER_EVENT_CANCEL;
        }
    } else if (m_held) {
        if (pressed) return false;
        m_held = false;
        if (m_press == Button::None || buttonAt(event.x, event.y) != m_press) return false;
        if (m_press == Button::Copy || m_press == Button::Paste) {
            if (RefPtr frame = page.focusController().focusedOrMainFrame())
                frame->editor().command(m_press == Button::Copy ? "Copy"_s : "Paste"_s).execute();
            return false;
        }
        // The page that asked for the keyboard is about to go.
        sos2_surface_keyboard(false);
        if (m_press == Button::Back) browserBack(page);
        else browserReload(page);
        return false;
    }
    event.x -= barWidth;
    return true;
}

bool SideBar::stale(WebCore::Page &page) const {
    if (!m_drawn) return true;
    for (int index = 0; index < buttons; ++index)
        if (m_available[index] != available(Button(index + 1), page)) return true;
    return false;
}

void drawButton(SkCanvas &canvas, const SkIRect &rect, const Icon &icon, SkColor face,
                SkColor mark) {
    SkPaint paint;
    paint.setColor(face);
    canvas.drawIRect(rect, paint);
    paint.setColor(mark);
    int left = rect.x() + (rect.width() - iconSize * iconScale) / 2;
    int top = rect.y() + (rect.height() - iconSize * iconScale) / 2;
    for (int row = 0; row < iconSize; ++row)
        for (int column = 0; column < iconSize; ++column)
            if (icon[row][column] == 'X')
                canvas.drawIRect(SkIRect::MakeXYWH(left + column * iconScale, top + row * iconScale,
                                                   iconScale, iconScale),
                                 paint);
}

static SkIRect buttonRect(int index) {
    return SkIRect::MakeXYWH((barWidth - barButton) / 2, buttonTop(index), barButton, barButton);
}

void SideBar::draw(SkCanvas &canvas, int height, WebCore::Page &page) {
    m_drawn = true;
    SkPaint paint;
    paint.setColor(barBand);
    canvas.drawIRect(SkIRect::MakeWH(barWidth, height), paint);
    for (int index = 0; index < buttons; ++index) {
        bool on = m_available[index] = available(Button(index + 1), page);
        drawButton(canvas, buttonRect(index), *icons[index], on ? barFace : dimFace,
                   on ? barMark : dimMark);
    }
}

}
