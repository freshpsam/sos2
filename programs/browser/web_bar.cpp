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
#include <skia/core/SkPathBuilder.h>
#include <sos2.h>
#include "web_scale.h"

namespace SOS2 {

static constexpr int iconScale = DESKTOP_SCALE;

// An arrow to the left.
static void backIcon(SkPathBuilder &lines, SkPathBuilder &) {
    lines.moveTo(4.5f, 0.5f).lineTo(0.5f, 4.5f).lineTo(4.5f, 8.5f);
    lines.moveTo(0.5f, 4.5f).lineTo(9, 4.5f);
}

// A circle open at the right, from just under the middle round to its
// arrowhead in the top right corner.
static void refreshIcon(SkPathBuilder &lines, SkPathBuilder &areas) {
    lines.addArc(SkRect::MakeLTRB(0.5f, 0.5f, 8.5f, 8.5f), 14, 301);
    areas.moveTo(8.5f, 0).lineTo(9, 0).lineTo(9, 3).lineTo(6, 3).lineTo(6, 2.5f).close();
}

// Two sheets, one over the other.
static void copyIcon(SkPathBuilder &lines, SkPathBuilder &) {
    lines.moveTo(5.5f, 2.5f).lineTo(5.5f, 0.5f).lineTo(0.5f, 0.5f).lineTo(0.5f, 5.5f);
    lines.lineTo(3.5f, 5.5f);
    lines.addRect(SkRect::MakeLTRB(3.5f, 2.5f, 8.5f, 8.5f));
}

// Two arrows, one each way.
static void switchIcon(SkPathBuilder &lines, SkPathBuilder &) {
    lines.moveTo(0, 2.5f).lineTo(8.5f, 2.5f);
    lines.moveTo(6.5f, 0.5f).lineTo(8.5f, 2.5f).lineTo(6.5f, 4.5f);
    lines.moveTo(9, 6.5f).lineTo(0.5f, 6.5f);
    lines.moveTo(2.5f, 4.5f).lineTo(0.5f, 6.5f).lineTo(2.5f, 8.5f);
}

// A cross.
static void closeIcon(SkPathBuilder &lines, SkPathBuilder &) {
    lines.moveTo(0.5f, 0.5f).lineTo(8.5f, 8.5f);
    lines.moveTo(8.5f, 0.5f).lineTo(0.5f, 8.5f);
}

static constexpr Icon icons[] = {backIcon, refreshIcon, copyIcon, switchIcon, closeIcon};

static constexpr int buttonTop(int index) { return barGap + index * (barButton + barGap); }

unsigned viewWidth() {
    static const unsigned width = surfaceColumns() - barWidth;
    return width;
}

unsigned barPixels() {
    static const unsigned pixels = surfacePixelsWide() - unsigned(deviceEdge(viewWidth()));
    return pixels;
}

SideBar::Button SideBar::buttonAt(int x, int y) {
    if (x < 0 || x >= barWidth) return Button::None;
    for (int index = 0; index < buttons; ++index) {
        int top = buttonTop(index) - barGap / 2;
        if (y >= top && y < top + barButton + barGap) return Button(index + 1);
    }
    return Button::None;
}

// Copy acts on the focused frame's selection.
SideBar::State SideBar::state(Button button, WebCore::Page &page) {
    auto on = [](bool available) { return available ? State::Available : State::Dim; };
    switch (button) {
        case Button::Back: return on(browserCanGoBack());
        case Button::Refresh: return State::Available;
        case Button::Copy: {
            RefPtr frame = page.focusController().focusedOrMainFrame();
            return on(frame && frame->editor().canCopy());
        }
        case Button::Switch: return windowCount() > 1 ? State::Available : State::Hidden;
        case Button::Close: return windowCount() > 1 ? on(popupInFront()) : State::Hidden;
        case Button::None: break;
    }
    return State::Hidden;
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
            if (state(m_press, page) != State::Available) m_press = Button::None;
            if (m_press != Button::None) sos2_haptic_tap();
            event.flags = USER_EVENT_CANCEL;
        }
    } else if (m_held) {
        if (pressed) return false;
        m_held = false;
        if (m_press == Button::None || buttonAt(event.x, event.y) != m_press) return false;
        if (m_press == Button::Copy) {
            if (RefPtr frame = page.focusController().focusedOrMainFrame())
                frame->editor().command("Copy"_s).execute();
            return false;
        }
        // The page or window that asked for the keyboard is about to go.
        sos2_surface_keyboard(false);
        if (m_press == Button::Back) browserBack(page);
        else if (m_press == Button::Refresh) browserReload(page);
        else if (m_press == Button::Switch) switchWindow();
        else closePopupInFront();
        return false;
    }
    event.x -= barWidth;
    return true;
}

bool SideBar::stale(WebCore::Page &page) const {
    if (!m_drawn) return true;
    for (int index = 0; index < buttons; ++index)
        if (m_states[index] != state(Button(index + 1), page)) return true;
    return false;
}

void drawButton(SkCanvas &canvas, const SkIRect &rect, Icon icon, SkColor face, SkColor mark) {
    SkPaint paint;
    paint.setColor(face);
    canvas.drawIRect(rect, paint);
    SkPathBuilder lines, areas;
    icon(lines, areas);
    canvas.save();
    canvas.translate(rect.x() + (rect.width() - iconSize * iconScale) / 2,
                     rect.y() + (rect.height() - iconSize * iconScale) / 2);
    canvas.scale(iconScale, iconScale);
    paint.setColor(mark);
    paint.setAntiAlias(true);
    canvas.drawPath(areas.detach(), paint);
    paint.setStyle(SkPaint::kStroke_Style);
    paint.setStrokeWidth(1);
    canvas.drawPath(lines.detach(), paint);
    canvas.restore();
}

static SkIRect buttonRect(int index) {
    return SkIRect::MakeXYWH((barWidth - barButton) / 2, buttonTop(index), barButton, barButton);
}

void SideBar::draw(SkCanvas &canvas, WebCore::Page &page) {
    m_drawn = true;
    SkPaint paint;
    paint.setColor(barBand);
    // All the bar's pixels, at any scale (barPixels).
    canvas.drawPaint(paint);
    for (int index = 0; index < buttons; ++index) {
        auto shown = m_states[index] = state(Button(index + 1), page);
        if (shown == State::Hidden) continue;
        bool on = shown == State::Available;
        drawButton(canvas, buttonRect(index), icons[index], on ? barFace : dimFace,
                   on ? barMark : dimMark);
    }
}

}
