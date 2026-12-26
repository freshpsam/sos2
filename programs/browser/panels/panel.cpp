#include "config.h"
#include "panel.h"
#include "browser/window.h"
#include <WebCore/Color.h>
#include <WebCore/FontCascade.h>
#include <WebCore/FontCascadeDescription.h>
#include <WebCore/FontCascadeInlines.h>
#include <WebCore/GraphicsContextSkia.h>
#include <WebCore/LocalFrame.h>
#include <WebCore/LocalFrameInlines.h>
#include <WebCore/Page.h>
#include <WebCore/TextRun.h>
#include <skia/core/SkCanvas.h>
#include <skia/core/SkPaint.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <sos2.h>

namespace SOS2::Panel {
using namespace WebCore;

PanelView *openPanel;
bool panelChanged;

bool open() { return openPanel; }

bool stale() { return openPanel && panelChanged; }

void draw(SkCanvas &canvas, int width, int height) {
    if (openPanel) openPanel->draw(canvas, width, height);
    panelChanged = false;
}

void handle(const user_event &event, int width, int height) {
    if (openPanel) openPanel->handle(event, width, height);
}

void dismiss() {
    if (openPanel) openPanel->dismiss();
}

void settle() {
    if (openPanel && openPanel->orphaned()) openPanel->dismiss();
}

// The close button, in a view's top right corner.
static SkIRect closeButton(int width) {
    return SkIRect::MakeXYWH(width - margin - button, gap, button, button);
}

int contentRight(int width) {
    return std::max(margin + 1, closeButton(width).left() - space);
}

bool onCloseButton(int width, int x, int y) {
    return closeButton(width).makeOutset(gap / 2, gap / 2).contains(x, y);
}

void drawFrame(SkCanvas &canvas, int width, int height, bool closing) {
    SkPaint paint;
    paint.setColor(barBand);
    canvas.drawIRect(SkIRect::MakeWH(width, height), paint);
    drawButton(canvas, closeButton(width), closeIcon, closing ? barMark : barFace,
               closing ? barFace : barMark);
}

const FontCascade &listFont() {
    static FontCascade *font;
    if (!font) {
        FontCascadeDescription description;
        description.setOneFamily("DejaVu Sans"_s);
        description.setSpecifiedSize(fontSize);
        description.setComputedSize(fontSize);
        font = new FontCascade(WTF::move(description));
        font->update();
    }
    return *font;
}

float baseline(const SkIRect &rect) {
    auto &metrics = listFont().metricsOfPrimaryFont();
    return rect.top() + (rect.height() + metrics.ascent() - metrics.descent()) / 2;
}

void drawText(GraphicsContext &context, const String &text, float x, float y, SkColor color) {
    context.setFillColor(Color(color));
    listFont().drawText(context, TextRun(text), {x, y});
}

int textButtonWidth(const String &label) {
    return std::max(int(BUTTON_WIDTH), int(std::ceil(listFont().width(label))) + 2 * textInset);
}

void drawTextButton(SkCanvas &canvas, GraphicsContext &context, const SkIRect &rect,
                    const String &label, bool pressed, bool enabled) {
    SkPaint paint;
    paint.setColor(pressed ? barMark : enabled ? barFace : dimFace);
    canvas.drawIRect(rect, paint);
    float x = rect.left() + (rect.width() - listFont().width(label)) / 2;
    drawText(context, label, x, baseline(rect), pressed ? barFace : enabled ? barMark : dimMark);
}

void PanelView::becomeOpen(Document *document) {
    if (openPanel && openPanel != this) openPanel->dismiss();
    openPanel = this;
    panelChanged = true;
    auto *page = document ? nullptr : pageInFront();
    if (RefPtr frame = page ? page->localMainFrame() : nullptr) document = frame->document();
    m_document = document;
    m_hasDocument = document;
    m_pressed = noTarget;
}

void PanelView::press(int target) {
    if (std::exchange(m_pressed, target) != target) panelChanged = true;
}

int PanelView::tapped(const user_event &event, const TargetAt &targetAt) {
    bool down = event.flags & USER_EVENT_DOWN;
    if (event.type != USER_EVENT_POINTER) return noTarget;
    if (event.flags & USER_EVENT_CANCEL) press(noTarget);
    else if (down && event.code == 1) {
        press(targetAt(event.x, event.y));
        if (m_pressed != noTarget) sos2_haptic_tap();
    } else if (!down && m_pressed != noTarget) {
        int chosen = m_pressed;
        press(noTarget);
        if (targetAt(event.x, event.y) == chosen) return chosen;
    }
    return noTarget;
}

// How far a press moves before it drags the list instead.
static constexpr int dragSlop = 8;

void RowList::reset(int count, int active) {
    m_count = count;
    m_offset = 0;
    m_active = active;
    m_reveal = active >= 0;
    m_pressed = noTarget;
    m_tracking = false;
    panelChanged = true;
}

void RowList::update(int count) {
    m_count = count;
    if (m_active >= count) m_active = noTarget;
    m_pressed = noTarget;
    m_tracking = false;
    panelChanged = true;
}

void RowList::draw(SkCanvas &canvas, const SkIRect &area, const DrawRow &drawRow) {
    if (std::exchange(m_reveal, false)) reveal(area);
    m_offset = std::clamp(m_offset, 0, maxOffset(area));
    SkPaint paint;
    canvas.save();
    canvas.clipIRect(area);
    {
        GraphicsContextSkia context(canvas, RenderingMode::Unaccelerated,
                                    RenderingPurpose::Unspecified);
        for (int index = m_offset / rowPitch; index < m_count; ++index) {
            auto row = rowRect(area, index);
            if (row.top() >= area.bottom()) break;
            bool pressed = index == m_pressed;
            // A ring in the gap around the row the arrows are on.
            if (index == m_active && m_pressed < 0) {
                paint.setColor(barMark);
                canvas.drawIRect(row.makeOutset(gap / 2, gap / 2), paint);
            }
            paint.setColor(pressed ? barMark : barFace);
            canvas.drawIRect(row, paint);
            drawRow(context, row, index, pressed);
        }
    }
    canvas.restore();
    int content = m_count * rowPitch - gap;
    if (content > area.height()) {
        int thumb = std::max(button, int(int64_t(area.height()) * area.height() / content));
        int top = area.top() + int(int64_t(area.height() - thumb) * m_offset / maxOffset(area));
        paint.setColor(barFace);
        canvas.drawIRect(SkIRect::MakeXYWH(area.right() + space / 2 - 2, top, 4, thumb), paint);
    }
}

int RowList::handle(const user_event &event, const SkIRect &area, const TargetAt &targetAt) {
    if (event.type == USER_EVENT_KEY) {
        if (!(event.flags & USER_EVENT_DOWN)) return noTarget;
        if (event.code == keyEscape) return closeTarget;
        if (event.code == keyUp || event.code == keyDown)
            step(event.code == keyDown ? 1 : -1, area);
        else if ((event.code == keyEnter || event.code == keyPadEnter) && m_active >= 0)
            return m_active;
        return noTarget;
    }
    // Wheel ticks are positive upward.
    if (event.type == USER_EVENT_WHEEL) {
        scrollTo(m_offset - event.delta_y * rowPitch, area);
        return noTarget;
    }
    if (event.type != USER_EVENT_POINTER) return noTarget;
    auto target = [&](int x, int y) -> int {
        if (!area.contains(x, y)) return targetAt(x, y);
        int index = (y - area.top() + m_offset) / rowPitch;
        return index < m_count && rowRect(area, index).contains(x, y) ? index : noTarget;
    };
    bool down = event.flags & USER_EVENT_DOWN;
    if (event.flags & USER_EVENT_CANCEL) {
        press(noTarget);
        m_tracking = false;
    } else if (down && event.code == 1) {
        m_tracking = true;
        m_dragging = false;
        m_pressY = event.y;
        m_pressOffset = m_offset;
        press(target(event.x, event.y));
        if (m_pressed != noTarget) sos2_haptic_tap();
    } else if (m_tracking && down) {
        // Past the slop a press anywhere but on a button drags the list.
        if (!m_dragging && m_pressed >= noTarget && std::abs(event.y - m_pressY) > dragSlop) {
            m_dragging = true;
            press(noTarget);
        }
        if (m_dragging) scrollTo(m_pressOffset - (event.y - m_pressY), area);
    } else if (m_tracking) {
        m_tracking = false;
        int released = target(event.x, event.y);
        int chosen = m_pressed;
        press(noTarget);
        if (!m_dragging && released == chosen) return chosen;
    }
    return noTarget;
}

SkIRect RowList::rowRect(const SkIRect &area, int index) const {
    return SkIRect::MakeXYWH(area.left(), area.top() + index * rowPitch - m_offset, area.width(),
                             rowPitch - gap);
}

int RowList::maxOffset(const SkIRect &area) const {
    return std::max(0, m_count * rowPitch - gap - area.height());
}

void RowList::press(int target) {
    if (std::exchange(m_pressed, target) != target) panelChanged = true;
}

void RowList::scrollTo(int offset, const SkIRect &area) {
    offset = std::clamp(offset, 0, maxOffset(area));
    if (std::exchange(m_offset, offset) != offset) panelChanged = true;
}

// The arrows move along the rows, the list following.
void RowList::step(int by, const SkIRect &area) {
    if (!m_count) return;
    int last = m_count - 1;
    m_active = m_active < 0 ? (by > 0 ? 0 : last) : std::clamp(m_active + by, 0, last);
    panelChanged = true;
    reveal(area);
}

void RowList::reveal(const SkIRect &area) {
    if (m_active < 0) return;
    int top = m_active * rowPitch, bottom = top + rowPitch - gap;
    if (top < m_offset) scrollTo(top, area);
    else if (bottom > m_offset + area.height()) scrollTo(bottom - area.height(), area);
}
}
