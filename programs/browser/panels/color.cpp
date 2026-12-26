#include "config.h"
#include "color.h"
#include "panel.h"
#include <WebCore/Color.h>
#include <WebCore/ColorChooser.h>
#include <WebCore/ColorChooserClient.h>
#include <skia/core/SkCanvas.h>
#include <skia/core/SkPaint.h>
#include <wtf/MainThread.h>
#include <wtf/RefCounted.h>
#include <algorithm>
#include <optional>

namespace SOS2 {
using namespace WebCore;
using namespace Panel;

namespace {
constexpr int columns = 12;

using Swatch = SRGBA<uint8_t>;

Swatch opaque(const Color &color) { return color.opaqueColor().toColorTypeLossy<Swatch>(); }

// Where the swatches go in a view: as large as they fit left of the close
// button, centred.
struct SwatchLayout {
    int left, top, cell, side; // the grid's corner, its pitch and a swatch's side

    SwatchLayout(int width, int height, int rows) {
        int gridWidth = contentRight(width) - margin, gridHeight = height - 2 * space;
        cell = std::max(1, std::min((gridWidth + gap) / columns, (gridHeight + gap) / rows));
        side = std::max(1, cell - gap);
        left = margin + (gridWidth - (columns * cell - gap)) / 2;
        top = space + (gridHeight - (rows * cell - gap)) / 2;
    }

    SkIRect swatch(unsigned index) const {
        return SkIRect::MakeXYWH(left + int(index % columns) * cell,
                                 top + int(index / columns) * cell, side, side);
    }
};

class ColorPicker final : public ColorChooser, public RefCounted<ColorPicker>, public PanelView {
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
        panelChanged = true;
    }

    // The control lost its focus, went or changed its type.
    void endChooser() final { close(); }

    void draw(SkCanvas &canvas, int width, int height) final {
        drawFrame(canvas, width, height, m_pressed == closeTarget);
        SwatchLayout layout(width, height, rows());
        SkPaint paint;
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

    void handle(const user_event &event, int width, int height) final {
        if (event.type == USER_EVENT_KEY) {
            if (event.code == keyEscape && (event.flags & USER_EVENT_DOWN)) close();
            return;
        }
        int chosen = tapped(event, [&](int x, int y) { return target(width, height, x, y); });
        if (chosen == noTarget) return;
        if (chosen >= 0)
            if (RefPtr client = m_client.get()) client->didChooseColor(Color(*m_swatches[chosen]));
        close();
    }

    void dismiss() final { close(); }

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
        becomeOpen();
        m_keep = this;
    }

    void close() {
        if (!isOpen()) return;
        openPanel = nullptr;
        // As WebKit's choosers end, the control hears it afterwards: it may be
        // going now. Shown again by then, the chooser has not ended.
        callOnMainRunLoop([picker = std::exchange(m_keep, nullptr).releaseNonNull()] {
            if (picker->isOpen()) return;
            if (RefPtr control = picker->m_client.get()) control->didEndChooser();
        });
    }

    int target(int width, int height, int x, int y) const {
        if (onCloseButton(width, x, y)) return closeTarget;
        SwatchLayout layout(width, height, rows());
        int dx = x - layout.left + gap / 2, dy = y - layout.top + gap / 2;
        if (dx < 0 || dy < 0) return noTarget;
        int column = dx / layout.cell, row = dy / layout.cell;
        if (column >= columns || row >= rows()) return noTarget;
        unsigned index = row * columns + column;
        return index < m_swatches.size() && m_swatches[index] ? int(index) : noTarget;
    }

    WeakPtr<ColorChooserClient> m_client;
    RefPtr<ColorPicker> m_keep; // while open
    Vector<std::optional<Swatch>> m_swatches; // a row each, the suggestions' with gaps
    Swatch m_current;
};
}

RefPtr<ColorChooser> createColorPicker(ColorChooserClient &client, const Color &color) {
    return ColorPicker::create(client, color);
}
}
