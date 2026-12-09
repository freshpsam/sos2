#include "config.h"
#include "web_picker.h"
#include "web_bar.h"
#include <WebCore/Color.h>
#include <WebCore/ColorChooser.h>
#include <WebCore/ColorChooserClient.h>
#include <skia/core/SkCanvas.h>
#include <skia/core/SkPaint.h>
#include <wtf/MainThread.h>
#include <wtf/RefCounted.h>
#include <wtf/WeakPtr.h>
#include <algorithm>
#include <sos2.h>

namespace SOS2 {
using namespace WebCore;

namespace {
// The side bar's measures (web_bar.h), and 12 pixels from the edges.
constexpr int button = barButton, gap = barGap, margin = 12, columns = 12;

constexpr Icon closeIcon = {
    "X.......X", ".X.....X.", "..X...X..", "...X.X...", "....X....",
    "...X.X...", "..X...X..", ".X.....X.", "X.......X",
};

using Swatch = SRGBA<uint8_t>;

Swatch opaque(const Color &color) { return color.opaqueColor().toColorTypeLossy<Swatch>(); }

// Where everything goes in a view: the close button in its top right corner,
// the swatches as large as they fit left of it, centred.
struct Layout {
    SkIRect close;
    int left, top, cell, side; // the grid's corner, its pitch and a swatch's side

    Layout(int width, int height, int rows) {
        close = SkIRect::MakeXYWH(width - margin - button, margin, button, button);
        int gridWidth = width - 3 * margin - button, gridHeight = height - 2 * margin;
        cell = std::max(1, std::min((gridWidth + gap) / columns, (gridHeight + gap) / rows));
        side = std::max(1, cell - gap);
        left = margin + (gridWidth - (columns * cell - gap)) / 2;
        top = margin + (gridHeight - (rows * cell - gap)) / 2;
    }

    SkIRect swatch(unsigned index) const {
        return SkIRect::MakeXYWH(left + int(index % columns) * cell,
                                 top + int(index / columns) * cell, side, side);
    }
};

// What a point is on. Taps count up to half the gap around a target.
constexpr int closeTarget = -2, noTarget = -1;

class ColorPicker;
// The open chooser; its control holds it as well (ColorInputType).
RefPtr<ColorPicker> openPicker;

class ColorPicker final : public ColorChooser, public RefCounted<ColorPicker> {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(ColorPicker);

public:
    static Ref<ColorPicker> create(ColorChooserClient &client, const Color &color) {
        Ref picker = adoptRef(*new ColorPicker(client));
        picker->show(color);
        return picker;
    }

    void ref() const final { RefCounted::ref(); }

    void deref() const final { RefCounted::deref(); }

    // The control's chooser again, after it closed or while it shows.
    void reattachColorChooser(const Color &color) final { show(color); }

    void setSelectedColor(const Color &color) final {
        m_current = opaque(color);
        m_drawn = false;
    }

    // The control lost its focus, went or changed its type.
    void endChooser() final { close(); }

    bool drawn() const { return m_drawn; }

    void draw(SkCanvas &canvas, int width, int height) {
        m_drawn = true;
        SkPaint paint;
        paint.setColor(barBand);
        canvas.drawIRect(SkIRect::MakeWH(width, height), paint);
        Layout layout(width, height, rows());
        bool closing = m_pressed == closeTarget;
        drawButton(canvas, layout.close, closeIcon, closing ? barMark : barFace,
                   closing ? barFace : barMark);
        bool framed = false;
        for (unsigned index = 0; index < m_swatches.size(); ++index) {
            if (!m_swatches[index]) continue;
            auto &swatch = *m_swatches[index];
            auto rect = layout.swatch(index);
            // A ring in the gap: around the swatch pressed, or else the
            // control's own colour, once.
            bool current = !framed && swatch == m_current && m_pressed < 0;
            if (int(index) == m_pressed || current) {
                framed = true;
                paint.setColor(barMark);
                canvas.drawIRect(rect.makeOutset(gap / 2, gap / 2), paint);
            }
            paint.setColor(SkColor(Color(swatch)));
            canvas.drawIRect(rect, paint);
        }
    }

    void handle(const user_event &event, int width, int height) {
        if (event.type == USER_EVENT_KEY) {
            if (event.code == 1 && (event.flags & USER_EVENT_DOWN)) close();
            return;
        }
        if (event.type != USER_EVENT_POINTER) return;
        bool pressed = event.flags & USER_EVENT_DOWN;
        if (event.flags & USER_EVENT_CANCEL) press(noTarget);
        else if (pressed && event.code == 1) {
            press(target(Layout(width, height, rows()), event.x, event.y));
            if (m_pressed != noTarget) sos2_haptic_tap();
        } else if (!pressed && m_pressed != noTarget) {
            int released = target(Layout(width, height, rows()), event.x, event.y);
            int chosen = m_pressed;
            press(noTarget);
            if (released != chosen) return;
            if (chosen >= 0)
                if (RefPtr client = m_client.get())
                    client->didChooseColor(Color(*m_swatches[chosen]));
            close();
        }
    }

private:
    explicit ColorPicker(ColorChooserClient &client) : m_client(client) { }

    int rows() const { return int((m_swatches.size() + columns - 1) / columns); }

    void show(const Color &color) {
        m_current = opaque(color);
        m_swatches.clear();
        if (RefPtr client = m_client.get()) {
            for (auto &suggestion : client->suggestedColors()) {
                if (m_swatches.size() == columns) break;
                m_swatches.append(opaque(suggestion));
            }
            // A row of its own.
            while (m_swatches.size() % columns) m_swatches.append(std::nullopt);
        }
        // Greys from white to black, then the twelve hues 30 degrees apart, from
        // light to dark.
        for (int i = 0; i < columns; ++i) {
            auto value = uint8_t(255 - i * 255 / (columns - 1));
            m_swatches.append(Swatch{value, value, value});
        }
        for (float lightness : {85.f, 70.f, 50.f, 35.f, 20.f})
            for (int i = 0; i < columns; ++i)
                m_swatches.append(convertColor<Swatch>(HSLA<float>{i * 30.f, 100, lightness}));
        m_pressed = noTarget;
        m_drawn = false;
        if (openPicker && openPicker != this) openPicker->close();
        openPicker = this;
    }

    void close() {
        if (openPicker != this) return;
        openPicker = nullptr;
        // As WebKit's choosers end, the control hears it afterwards: it may be
        // going now. Shown again by then, the chooser has not ended.
        callOnMainRunLoop([picker = Ref{*this}] {
            if (openPicker == picker.ptr()) return;
            if (RefPtr control = picker->m_client.get()) control->didEndChooser();
        });
    }

    void press(int target) {
        if (target != m_pressed) m_drawn = false;
        m_pressed = target;
    }

    int target(const Layout &layout, int x, int y) const {
        auto close = layout.close.makeOutset(gap / 2, gap / 2);
        if (close.contains(x, y)) return closeTarget;
        int dx = x - layout.left + gap / 2, dy = y - layout.top + gap / 2;
        if (dx < 0 || dy < 0) return noTarget;
        int column = dx / layout.cell, row = dy / layout.cell;
        if (column >= columns || row >= rows()) return noTarget;
        unsigned index = row * columns + column;
        return index < m_swatches.size() && m_swatches[index] ? int(index) : noTarget;
    }

    WeakPtr<ColorChooserClient> m_client;
    Vector<std::optional<Swatch>> m_swatches; // a row each, the suggestions' with gaps
    Swatch m_current;
    // A swatch's index, closeTarget or noTarget: what a press on the panel is
    // on.
    int m_pressed = noTarget;
    bool m_drawn = false;
};
}

RefPtr<ColorChooser> createColorPicker(ColorChooserClient &client, const Color &color) {
    return ColorPicker::create(client, color);
}

namespace ColorPanel {
bool open() { return !!openPicker; }

bool stale() { return openPicker && !openPicker->drawn(); }

void draw(SkCanvas &canvas, int width, int height) {
    if (openPicker) openPicker->draw(canvas, width, height);
}

void handle(const user_event &event, int width, int height) {
    if (RefPtr picker = openPicker) picker->handle(event, width, height);
}
}
}
