#include "config.h"
#include "web_picker.h"
#include "web_bar.h"
#include "web_input.h"
#include <WebCore/Color.h>
#include <WebCore/ColorChooser.h>
#include <WebCore/ColorChooserClient.h>
#include <WebCore/DataListSuggestionInformation.h>
#include <WebCore/DataListSuggestionPicker.h>
#include <WebCore/DataListSuggestionsClient.h>
#include <WebCore/FileChooser.h>
#include <WebCore/FontCascade.h>
#include <WebCore/FontCascadeDescription.h>
#include <WebCore/FontCascadeInlines.h>
#include <WebCore/GraphicsContextSkia.h>
#include <WebCore/MIMETypeRegistry.h>
#include <WebCore/Pasteboard.h>
#include <WebCore/PasteboardContext.h>
#include <WebCore/StringTruncator.h>
#include <WebCore/TextRun.h>
#include <skia/core/SkCanvas.h>
#include <skia/core/SkPaint.h>
#include <skia/core/SkPathBuilder.h>
#include <wtf/FileSystem.h>
#include <wtf/MainThread.h>
#include <wtf/RefCounted.h>
#include <wtf/WeakPtr.h>
#include <wtf/text/MakeString.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <dirent.h>
#include <sys/stat.h>
#include <sos2.h>

namespace SOS2 {
using namespace WebCore;

namespace {
// Start level with Back on the side bar. Leave a group space between the
// list and the close button, and below the bottom row of actions.
constexpr int button = barButton, gap = barGap, margin = DESKTOP_MARGIN, space = DESKTOP_SPACE;
constexpr int columns = 12;

// A cross, corner to corner.
void closeIcon(SkPathBuilder &lines, SkPathBuilder &) {
    lines.moveTo(0.5f, 0.5f).lineTo(8.5f, 8.5f);
    lines.moveTo(8.5f, 0.5f).lineTo(0.5f, 8.5f);
}

// What a point is on: an index, or one of these, the last a panel's own
// (the file chooser's Choose button, a prompt's field). Taps count up to
// half the gap around a target.
constexpr int panelTarget = -3, closeTarget = -2, noTarget = -1;

// The close button, in a view's top right corner.
SkIRect closeButton(int width) {
    return SkIRect::MakeXYWH(width - margin - button, gap, button, button);
}

int contentRight(int width) {
    return std::max(margin + 1, closeButton(width).left() - space);
}

bool onCloseButton(int width, int x, int y) {
    return closeButton(width).makeOutset(gap / 2, gap / 2).contains(x, y);
}

// A panel's band and its close button, pressed or not.
void drawFrame(SkCanvas &canvas, int width, int height, bool closing) {
    SkPaint paint;
    paint.setColor(barBand);
    canvas.drawIRect(SkIRect::MakeWH(width, height), paint);
    drawButton(canvas, closeButton(width), closeIcon, closing ? barMark : barFace,
               closing ? barFace : barMark);
}

// The panel open now, if any. Its picker keeps itself while it is.
class PanelView;
PanelView *openPanel;

class PanelView {
public:
    virtual bool drawn() const = 0;
    virtual void draw(SkCanvas &, int width, int height) = 0;
    virtual void handle(const user_event &, int width, int height) = 0;
    // Another panel takes its place.
    virtual void dismiss() = 0;

protected:
    virtual ~PanelView() = default;

    bool isOpen() const { return openPanel == this; }

    void becomeOpen() {
        if (openPanel && openPanel != this) openPanel->dismiss();
        openPanel = this;
    }
};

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
        m_drawn = false;
    }

    // The control lost its focus, went or changed its type.
    void endChooser() final { close(); }

    bool drawn() const final { return m_drawn; }

    void draw(SkCanvas &canvas, int width, int height) final {
        m_drawn = true;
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
            if (event.code == 1 && (event.flags & USER_EVENT_DOWN)) close();
            return;
        }
        if (event.type != USER_EVENT_POINTER) return;
        bool pressed = event.flags & USER_EVENT_DOWN;
        if (event.flags & USER_EVENT_CANCEL) press(noTarget);
        else if (pressed && event.code == 1) {
            press(target(width, height, event.x, event.y));
            if (m_pressed != noTarget) sos2_haptic_tap();
        } else if (!pressed && m_pressed != noTarget) {
            int released = target(width, height, event.x, event.y);
            int chosen = m_pressed;
            press(noTarget);
            if (released != chosen) return;
            if (chosen >= 0)
                if (RefPtr client = m_client.get())
                    client->didChooseColor(Color(*m_swatches[chosen]));
            close();
        }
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
        m_pressed = noTarget;
        m_drawn = false;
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

    void press(int target) {
        if (target != m_pressed) m_drawn = false;
        m_pressed = target;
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
    // A swatch's index, closeTarget or noTarget: what a press on the panel is
    // on.
    int m_pressed = noTarget;
    bool m_drawn = false;
};

// The list's rows: a button's height with a gap below, the text in the
// side bar's mark colour (a label dimmer), and how far a press moves before
// it drags the list instead. A dialog's field and buttons are a row high,
// its message in lines a little taller than the font.
constexpr int rowPitch = button + gap, textInset = DESKTOP_INSET, dragSlop = 8;
// DejaVu Sans at 20 px has the desktop's text's capital height at
// DESKTOP_SCALE, about 14.6 px.
constexpr float fontSize = 20;
constexpr int lineHeight = int(fontSize) + gap;
constexpr SkColor labelMark = dimMark;
// Physical keys (user_abi.h).
constexpr uint32_t keyEscape = 1, keyBackspace = 14, keyEnter = 28, keyV = 47, keyPadEnter = 96,
                   keyUp = 103, keyDown = 108;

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

Color textColor(SkColor color) {
    return SRGBA<uint8_t>{uint8_t(SkColorGetR(color)), uint8_t(SkColorGetG(color)),
                          uint8_t(SkColorGetB(color)), uint8_t(SkColorGetA(color))};
}

// Where a line of the list's font sits in a rectangle: its baseline, the
// text centred between the rectangle's top and bottom.
float baseline(const SkIRect &rect) {
    auto &metrics = listFont().metricsOfPrimaryFont();
    return rect.top() + (rect.height() + metrics.ascent() - metrics.descent()) / 2;
}

void drawText(GraphicsContext &context, const String &text, float x, float y, SkColor color) {
    context.setFillColor(textColor(color));
    listFont().drawText(context, TextRun(text), {x, y});
}

// Make a standard button wider only when the label needs it.
int textButtonWidth(const String &label) {
    return std::max(int(BUTTON_WIDTH), int(std::ceil(listFont().width(label))) + 2 * textInset);
}

// Its face and the word on it, their colours swapped while it is pressed,
// dim while it does nothing.
void drawTextButton(SkCanvas &canvas, GraphicsContext &context, const SkIRect &rect,
                    const String &label, bool pressed, bool enabled = true) {
    SkPaint paint;
    paint.setColor(pressed ? barMark : enabled ? barFace : dimFace);
    canvas.drawIRect(rect, paint);
    float x = rect.left() + (rect.width() - listFont().width(label)) / 2;
    drawText(context, label, x, baseline(rect), pressed ? barFace : enabled ? barMark : dimMark);
}

// Rows a button high in an area of a panel, dragged or wheeled to scroll and
// walked with the arrows: the suggestions' and the file chooser's. Its panel
// draws what each row says, and acts on the row a tap or Enter takes.
class RowList {
public:
    // New rows, from the top. One active starts the arrows from it, and is
    // brought into view when drawn.
    void reset(int count, int active = noTarget) {
        m_count = count;
        m_offset = 0;
        m_active = active;
        m_reveal = active >= 0;
        m_pressed = noTarget;
        m_tracking = false;
        m_stale = true;
    }

    // The rows changed in place: the list stays where it is.
    void update(int count) {
        m_count = count;
        if (m_active >= count) m_active = noTarget;
        m_pressed = noTarget;
        m_tracking = false;
        m_stale = true;
    }

    // A row's index, closeTarget, another of the panel's targets or
    // noTarget: what a press is on.
    int pressed() const { return m_pressed; }

    // Whether it no longer looks as it was last drawn.
    bool stale() const { return m_stale; }

    // Where the rows end in an area, for what goes after them.
    int bottom(const SkIRect &area) const { return area.top() + m_count * rowPitch - m_offset; }

    // Draws the rows in view, each with drawRow(context, row, index, pressed)
    // over its face, and, when there are more than the area holds, where
    // they are: a thumb in the margin right of it.
    template <typename DrawRow>
    void draw(SkCanvas &canvas, const SkIRect &area, const DrawRow &drawRow) {
        m_stale = false;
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
            canvas.drawIRect(SkIRect::MakeXYWH(area.right() + space / 2 - 2, top, 4, thumb),
                             paint);
        }
    }

    // A key, wheel or pointer event: what a tap or Enter took (a row, or
    // what targetAt(x, y) says a point outside the rows is on), closeTarget
    // for Escape, else noTarget.
    template <typename TargetAt>
    int handle(const user_event &event, const SkIRect &area, const TargetAt &targetAt) {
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

private:
    SkIRect rowRect(const SkIRect &area, int index) const {
        return SkIRect::MakeXYWH(area.left(), area.top() + index * rowPitch - m_offset,
                                 area.width(), rowPitch - gap);
    }

    int maxOffset(const SkIRect &area) const {
        return std::max(0, m_count * rowPitch - gap - area.height());
    }

    void press(int target) {
        if (target != m_pressed) m_stale = true;
        m_pressed = target;
    }

    void scrollTo(int offset, const SkIRect &area) {
        offset = std::clamp(offset, 0, maxOffset(area));
        if (offset != m_offset) m_stale = true;
        m_offset = offset;
    }

    // The arrows move along the rows, the list following.
    void step(int by, const SkIRect &area) {
        if (!m_count) return;
        int last = m_count - 1;
        m_active = m_active < 0 ? (by > 0 ? 0 : last) : std::clamp(m_active + by, 0, last);
        m_stale = true;
        reveal(area);
    }

    void reveal(const SkIRect &area) {
        if (m_active < 0) return;
        int top = m_active * rowPitch, bottom = top + rowPitch - gap;
        if (top < m_offset) scrollTo(top, area);
        else if (bottom > m_offset + area.height()) scrollTo(bottom - area.height(), area);
    }

    int m_count = 0;
    int m_offset = 0; // how far the rows are scrolled up
    // What a press is on, and the row the arrows are on.
    int m_pressed = noTarget, m_active = noTarget;
    // A press being followed, where it began and the offset then, and
    // whether it drags the list.
    bool m_tracking = false, m_dragging = false;
    int m_pressY = 0, m_pressOffset = 0;
    bool m_stale = true, m_reveal = false;
};

// A text field's datalist suggestions (TextFieldInputType): rows from the
// top left, the close button right of them.
class SuggestionPicker final : public DataListSuggestionPicker,
                               public RefCounted<SuggestionPicker>,
                               public PanelView {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(SuggestionPicker);

public:
    static Ref<SuggestionPicker> create(DataListSuggestionsClient &client) {
        return adoptRef(*new SuggestionPicker(client));
    }

    void ref() const final { RefCounted::ref(); }

    void deref() const final { RefCounted::deref(); }

    // A tap on the field or its arrow shows the list. Typing changes one
    // shown; with none shown the field goes on without (its Enter submits
    // again, which a picker it keeps would take).
    void displayWithActivationType(DataListSuggestionActivationType type) final {
        bool tapped = type == DataListSuggestionActivationType::ControlClicked ||
                      type == DataListSuggestionActivationType::IndicatorClicked;
        Vector<DataListSuggestion> suggestions;
        if (m_client && (tapped || isOpen())) suggestions = m_client->suggestions();
        if (suggestions.isEmpty()) {
            end();
            return;
        }
        if (isOpen()) m_list.update(suggestions.size());
        else m_list.reset(suggestions.size());
        m_suggestions = WTF::move(suggestions);
        becomeOpen();
        m_keep = this;
    }

    // The field lost its focus or its list.
    void close() final { end(); }

    void detach() final {
        m_client = nullptr;
        hide();
    }

    bool drawn() const final { return !m_list.stale(); }

    void draw(SkCanvas &canvas, int width, int height) final {
        drawFrame(canvas, width, height, m_list.pressed() == closeTarget);
        auto &font = listFont();
        auto list = area(width, height);
        float available = list.width() - 2 * textInset;
        m_list.draw(canvas, list,
                    [&](GraphicsContext &context, const SkIRect &row, int index, bool pressed) {
                        float y = baseline(row);
                        auto &suggestion = m_suggestions[index];
                        float labelWidth = 0;
                        if (!suggestion.label.isEmpty() && suggestion.label != suggestion.value) {
                            auto label = StringTruncator::rightTruncate(
                                suggestion.label, available / 2, font, labelWidth);
                            drawText(context, label, row.right() - textInset - labelWidth, y,
                                     pressed ? barFace : labelMark);
                            labelWidth += textInset;
                        }
                        auto value = StringTruncator::rightTruncate(suggestion.value,
                                                                    available - labelWidth, font);
                        drawText(context, value, row.left() + textInset, y,
                                 pressed ? barFace : barMark);
                    });
    }

    void handle(const user_event &event, int width, int height) final {
        int chosen = m_list.handle(event, area(width, height), [&](int x, int y) {
            return onCloseButton(width, x, y) ? closeTarget : noTarget;
        });
        if (chosen == closeTarget) end();
        else if (chosen >= 0) choose(chosen);
    }

    void dismiss() final { end(); }

private:
    explicit SuggestionPicker(DataListSuggestionsClient &client) : m_client(&client) { }

    // Where the rows go: left of the close button's column.
    static SkIRect area(int width, int height) {
        // Five complete rows fit above the keyboard, ten with it hidden.
        return SkIRect::MakeLTRB(margin, gap, contentRight(width), std::max(gap + 1, height - gap));
    }

    void hide() {
        if (!isOpen()) return;
        openPanel = nullptr;
        // Its client holds it while it hears of it; the panel no longer does.
        callOnMainRunLoop([keep = std::exchange(m_keep, nullptr)] { });
    }

    // Closes it. The field hears it afterwards (it may be going now), unless
    // the list showed again by then.
    void end() {
        hide();
        callOnMainRunLoop([picker = Ref{*this}] {
            if (picker->isOpen() || !picker->m_client) return;
            picker->m_client->didCloseSuggestions();
        });
    }

    void choose(int index) {
        Ref protectedThis{*this};
        hide();
        auto value = m_suggestions[index].value;
        // Its events may take the field away.
        if (m_client) m_client->didSelectDataListOption(value);
        if (m_client) m_client->didCloseSuggestions();
    }

    CheckedPtr<DataListSuggestionsClient> m_client;
    RefPtr<SuggestionPicker> m_keep; // while open
    Vector<DataListSuggestion> m_suggestions;
    RowList m_list;
};

// One entry in the file picker.
struct FolderEntry {
    String name;
    bool folder = false;
    uint64_t size = 0;
};

// Keep the size column narrow enough for phone displays.
String sizeText(uint64_t size) {
    if (size < 10000) return String::number(size);
    if (size < 10 << 20) return makeString((size + 1023) >> 10, " KiB"_s);
    return makeString(size >> 20, " MiB"_s);
}

// A file control's chooser (openFileChooser): the folder's path along the
// top, its rows below, and for several files or a folder the Choose button
// along the bottom.
class FileChooserPanel final : public PanelView {
public:
    void open(FileChooser &chooser) {
        // Another control's while one is open: that one's is cancelled.
        cancel();
        m_chooser = &chooser;
        auto &settings = chooser.settings();
        m_chosen.clear();
        if (several()) {
            for (auto &file : settings.selectedFiles)
                if (inAllowedRoot(file)) m_chosen.append(file);
        }
        becomeOpen();
        // Where the files it holds are, else where the last chooser was.
        auto start = settings.selectedFiles.isEmpty()
                         ? m_lastFolder
                         : FileSystem::parentPath(settings.selectedFiles[0]);
        show(inAllowedRoot(start) ? start : rootFolder);
    }

    bool drawn() const final { return m_drawn && !m_list.stale(); }

    void draw(SkCanvas &canvas, int width, int height) final {
        m_drawn = true;
        drawFrame(canvas, width, height, m_list.pressed() == closeTarget);
        auto &font = listFont();
        auto list = area(width, height);
        float available = list.width() - 2 * textInset;
        m_list.draw(canvas, list,
                    [&](GraphicsContext &context, const SkIRect &row, int index, bool pressed) {
                        auto &entry = m_entries[index];
                        float y = baseline(row), sizeWidth = 0;
                        if (!entry.folder) {
                            auto size = sizeText(entry.size);
                            sizeWidth = font.width(size);
                            drawText(context, size, row.right() - textInset - sizeWidth, y,
                                     pressed ? barFace : labelMark);
                            sizeWidth += textInset;
                        }
                        // A folder's name ends in a slash, as in Shell; a file
                        // marked to be chosen has a tick before it.
                        auto name = entry.folder ? makeString(entry.name, '/')
                                    : marked(entry) ? makeString(u'\u2713', ' ', entry.name)
                                                    : entry.name;
                        drawText(context,
                                 StringTruncator::rightTruncate(name, available - sizeWidth, font),
                                 row.left() + textInset, y, pressed ? barFace : barMark);
                    });
        GraphicsContextSkia context(canvas, RenderingMode::Unaccelerated,
                                    RenderingPurpose::Unspecified);
        // The folder's path, its end when it is long.
        auto title = SkIRect::MakeXYWH(margin, gap, list.width(), button);
        float titleWidth = 0;
        drawText(context, StringTruncator::leftTruncate(m_folder, title.width(), font, titleWidth),
                 title.left(), baseline(title), barMark);
        // Under ".." alone, why there is nothing to choose.
        if (m_entries.size() <= (m_folder == rootFolder ? 0u : 1u)) {
            auto note = SkIRect::MakeXYWH(list.left(), m_list.bottom(list), list.width(), button);
            if (note.bottom() <= list.bottom())
                drawText(context, m_unreadable ? "Cannot read this folder"_s : "Nothing here"_s,
                         note.left() + textInset, baseline(note), labelMark);
        }
        if (hasButton())
            drawTextButton(canvas, context, chooseButton(width, height), buttonLabel(),
                           m_list.pressed() == panelTarget,
                           folders() ? m_folder != rootFolder : !m_chosen.isEmpty());
    }

    void handle(const user_event &event, int width, int height) final {
        if (event.type == USER_EVENT_KEY && (event.flags & USER_EVENT_DOWN) &&
            event.code == keyBackspace) {
            up();
            return;
        }
        int chosen = m_list.handle(event, area(width, height), [&](int x, int y) {
            if (onCloseButton(width, x, y)) return closeTarget;
            bool onButton =
                hasButton() && chooseButton(width, height).makeOutset(gap / 2, gap / 2).contains(x, y);
            return onButton ? panelTarget : noTarget;
        });
        if (chosen == closeTarget) cancel();
        else if (chosen == panelTarget) {
            if (folders()) {
                if (m_folder != rootFolder) choose({m_folder});
            } else if (!m_chosen.isEmpty()) choose(m_chosen);
        } else if (chosen >= 0) take(m_entries[chosen]);
    }

    // The control hears it once the panel taking its place is open: its
    // cancel event's script may open one too.
    void dismiss() final {
        if (RefPtr chooser = close())
            callOnMainRunLoop([chooser = chooser.releaseNonNull()] { chooser->cancelFileChoosing(); });
    }

private:
    const FileChooserSettings &settings() const { return m_chooser->settings(); }

    bool folders() const { return settings().allowsDirectories; }

    bool several() const { return settings().allowsMultipleFiles && !folders(); }

    bool hasButton() const { return folders() || several(); }

    String buttonLabel() const {
        if (folders()) return "CHOOSE THIS FOLDER"_s;
        return m_chosen.isEmpty() ? "CHOOSE"_s : makeString("CHOOSE "_s, m_chosen.size());
    }

    bool marked(const FolderEntry &entry) const {
        return several() && m_chosen.contains(FileSystem::pathByAppendingComponent(m_folder, entry.name));
    }

    // Where the rows go: below the folder's path, left of the close button's
    // column, above the Choose button.
    SkIRect area(int width, int height) const {
        int top = gap + rowPitch;
        int bottom = (hasButton() ? chooseButton(width, height).top() : height) - gap;
        return SkIRect::MakeLTRB(margin, top, contentRight(width), std::max(top + 1, bottom));
    }

    SkIRect chooseButton(int width, int height) const {
        int buttonWidth = textButtonWidth(buttonLabel());
        return SkIRect::MakeXYWH(width - margin - buttonWidth, height - space - button,
                                 buttonWidth, button);
    }

    // Whether a file may be what the control asks for (its accept
    // attribute): its extension is listed, or its type is, as far as the
    // browser knows types (MIMETypeRegistrySOS2.cpp). One of a type it does
    // not know may be one of the types asked for.
    bool accepts(const String &name) const {
        auto &types = settings().acceptMIMETypes;
        auto &extensions = settings().acceptFileExtensions;
        if (types.isEmpty() && extensions.isEmpty()) return true;
        size_t dot = name.reverseFind('.');
        if (dot == notFound || !dot) return !types.isEmpty();
        auto extension = name.substring(dot).convertToASCIILowercase();
        if (extensions.contains(extension)) return true;
        auto type = MIMETypeRegistry::mimeTypeForExtension(StringView(extension).substring(1));
        if (type.isEmpty()) return !types.isEmpty();
        for (auto &accepted : types) {
            if (accepted == type) return true;
            if (accepted.endsWith("/*"_s) && type.startsWith(StringView(accepted).left(accepted.length() - 1)))
                return true;
        }
        return false;
    }

    static constexpr auto rootFolder = "/data"_s;
    static constexpr auto defaultFolder = "/data/downloads"_s;

    static bool inAllowedRoot(const String &folder) {
        if (folder == rootFolder) return true;
        if (!folder.startsWith("/data/"_s)) return false;
        StringView rest = StringView(folder).substring(6);
        if (rest.isEmpty()) return false;
        bool first = true;
        while (!rest.isEmpty()) {
            size_t slash = rest.find('/');
            StringView segment = slash == notFound ? rest : rest.left(slash);
            if (segment.isEmpty() || segment == "."_s || segment == ".."_s) return false;
            if (first) {
                if (hiddenEntry(rootFolder, segment.toString())) return false;
                first = false;
            }
            if (slash == notFound) break;
            rest = rest.substring(slash + 1);
        }
        return true;
    }

    // Internal browser profile directories and databases under /data must not
    // be exposed to pages through the file chooser.
    static bool hiddenEntry(const String &folder, const String &name) {
        if (name == "."_s || name == ".."_s) return true;
        if (folder != rootFolder) return false;
        return name == "saved"_s || name == "opfs"_s || name == "caches"_s ||
               name == "serviceworkers"_s || name == "temporary"_s || name == "notifications"_s ||
               name.startsWith("profile.db"_s) || name.endsWith(".db"_s) ||
               name.endsWith(".db-journal"_s) || name.endsWith(".db-wal"_s) ||
               name.endsWith(".db-shm"_s);
    }

    // Lists a folder within /data, the one it came from (a name in it) active.
    // A folder that went meanwhile shows /data instead.
    void show(const String &folder, const String &from = {}) {
        if (!inAllowedRoot(folder)) return show(rootFolder);
        DIR *directory = opendir(folder.utf8().data());
        if (!directory && folder != rootFolder) return show(rootFolder);
        m_folder = m_lastFolder = folder;
        m_unreadable = !directory;
        m_entries.clear();
        if (folder != rootFolder) m_entries.append({".."_s, true});
        size_t first = m_entries.size();
        while (auto *found = directory ? readdir(directory) : nullptr) {
            auto name = String::fromUTF8(found->d_name);
            if (name.isEmpty() || hiddenEntry(folder, name)) continue;
            struct stat info;
            bool haveStat = false;
            auto path = FileSystem::pathByAppendingComponent(folder, name).utf8();
            bool isFolder = found->d_type == DT_DIR;
            if (found->d_type == DT_UNKNOWN) {
                haveStat = !stat(path.data(), &info);
                isFolder = haveStat && S_ISDIR(info.st_mode);
            }
            if (!isFolder && (folders() || !accepts(name))) continue;
            FolderEntry entry{name, isFolder};
            if (!isFolder && (haveStat || !stat(path.data(), &info))) entry.size = info.st_size;
            m_entries.append(WTF::move(entry));
        }
        if (directory) closedir(directory);
        std::sort(m_entries.begin() + first, m_entries.end(), [](auto &a, auto &b) {
            return a.folder != b.folder ? a.folder : codePointCompareLessThan(a.name, b.name);
        });
        int active = noTarget;
        for (size_t i = first; !from.isNull() && i < m_entries.size(); ++i)
            if (m_entries[i].folder && m_entries[i].name == from) active = i;
        m_list.reset(m_entries.size(), active);
        m_drawn = false;
    }

    void up() {
        if (m_folder == rootFolder) return;
        size_t slash = m_folder.reverseFind('/');
        auto parent = slash ? m_folder.left(slash) : rootFolder;
        show(inAllowedRoot(parent) ? parent : rootFolder, m_folder.substring(slash + 1));
    }

    // A row tapped, or taken with Enter: a folder opens; a file is chosen,
    // or for several marked or unmarked.
    void take(const FolderEntry &entry) {
        if (entry.folder) {
            if (entry.name == ".."_s) up();
            else show(FileSystem::pathByAppendingComponent(m_folder, entry.name));
            return;
        }
        auto path = FileSystem::pathByAppendingComponent(m_folder, entry.name);
        if (!several()) return choose({path});
        if (!m_chosen.removeFirst(path)) m_chosen.append(path);
        m_drawn = false;
    }

    // Closes the panel, letting go of its chooser.
    RefPtr<FileChooser> close() {
        if (!isOpen()) return nullptr;
        openPanel = nullptr;
        return std::exchange(m_chooser, nullptr);
    }

    // The control hears it now, as it would from a chooser of the system's:
    // its input and change events, or its cancel event.
    void choose(Vector<String> paths) {
        if (RefPtr chooser = close()) chooser->chooseFiles(paths);
    }

    void cancel() {
        if (RefPtr chooser = close()) chooser->cancelFileChoosing();
    }

    RefPtr<FileChooser> m_chooser; // while open
    String m_folder, m_lastFolder = defaultFolder;
    bool m_unreadable = false;
    Vector<FolderEntry> m_entries; // ".." first but at the top, folders, then files
    Vector<String> m_chosen; // for several: the files marked, in the order marked
    RowList m_list;
    bool m_drawn = false;
};

FileChooserPanel &fileChooserPanel() {
    static auto *panel = new FileChooserPanel;
    return *panel;
}

// The lines text takes in a width: one for each of its own, broken between
// words where a line would be wider, and a word wider than a line on its
// own where it must. At most `limit` of them; more says whether there were
// more.
Vector<String> wrapText(const String &text, float width, unsigned limit, bool &more) {
    auto &font = listFont();
    Vector<String> lines;
    more = false;
    auto add = [&](const String &line) {
        if (lines.size() == limit) more = true;
        else lines.append(line);
        return !more;
    };
    for (auto paragraph : StringView(text).splitAllowingEmptyEntries('\n')) {
        String line;
        for (auto word : paragraph.split(' ')) {
            auto joined = line.isEmpty() ? word.toString() : makeString(line, ' ', word);
            if (font.width(joined) <= width) {
                line = WTF::move(joined);
                continue;
            }
            if (!line.isEmpty() && !add(line)) return lines;
            line = word.toString();
            while (font.width(line) > width) {
                float clipped = 0;
                auto part = StringTruncator::rightClipToCharacter(line, width, font, clipped, false);
                if (part.isEmpty()) part = line.left(1);
                if (!add(part)) return lines;
                line = line.substring(part.length());
            }
        }
        if (!add(line)) return lines;
    }
    return lines;
}

// A message with buttons along the bottom, and above them a prompt's field:
// a script's dialogs and the permission question.
class MessagePanel final : public PanelView {
public:
    // The button taken (an index of the buttons) or -1, and the field's text.
    using Answer = Function<void(int, String &&)>;

    void open(const String &message, Vector<String> &&buttons, std::optional<String> &&field,
              Answer &&answer) {
        // Asked again before an answer: the question before goes unanswered.
        finish(-1);
        // Before it takes the question: the panel it replaces tells its page,
        // whose script may meanwhile ask and be answered a dialog of its own.
        becomeOpen();
        m_message = message;
        m_buttons = WTF::move(buttons);
        m_field = WTF::move(field);
        m_answer = WTF::move(answer);
        m_pressed = noTarget;
        m_drawn = false;
        if (m_field) sos2_surface_keyboard(true);
    }

    bool showing() const { return isOpen(); }

    bool drawn() const final { return m_drawn; }

    void draw(SkCanvas &canvas, int width, int height) final {
        m_drawn = true;
        drawFrame(canvas, width, height, m_pressed == closeTarget);
        auto &font = listFont();
        GraphicsContextSkia context(canvas, RenderingMode::Unaccelerated,
                                    RenderingPurpose::Unspecified);
        for (unsigned i = 0; i < m_buttons.size(); ++i)
            drawTextButton(canvas, context, buttonRect(width, height, i), m_buttons[i],
                           m_pressed == int(i));
        int bottom = height - 2 * space - button;
        if (m_field) {
            auto field = fieldRect(width, height);
            bottom = field.top() - space;
            SkPaint paint;
            paint.setColor(barMark);
            canvas.drawIRect(field, paint);
            // The end of the text, where typing goes, and the caret after it.
            float textWidth = 0;
            auto shown = StringTruncator::leftTruncate(*m_field, field.width() - 2 * textInset - 4,
                                                       font, textWidth);
            drawText(context, shown, field.left() + textInset, baseline(field), barBand);
            paint.setColor(barBand);
            canvas.drawIRect(SkIRect::MakeXYWH(field.left() + textInset + int(std::ceil(textWidth)) + 1,
                                               field.top() + gap, 2, field.height() - 2 * gap),
                             paint);
        }
        // The message from the top, in the lines that fit left of the close
        // button; cut short, its last line ends in an ellipsis.
        auto text = SkIRect::MakeLTRB(margin, gap + (button - lineHeight) / 2,
                                      contentRight(width), bottom);
        bool more = false;
        auto lines = wrapText(m_message, text.width(), std::max(1, text.height() / lineHeight), more);
        for (unsigned i = 0; i < lines.size(); ++i) {
            auto line = lines[i];
            if (more && i + 1 == lines.size())
                line = StringTruncator::rightTruncate(makeString(line, u'\u2026'), text.width(), font);
            auto row = SkIRect::MakeXYWH(text.left(), text.top() + i * lineHeight, text.width(),
                                         lineHeight);
            drawText(context, line, row.left(), baseline(row), barMark);
        }
    }

    void handle(const user_event &event, int width, int height) final {
        if (event.type == USER_EVENT_KEY) {
            if (!(event.flags & USER_EVENT_DOWN)) return;
            if (event.code == keyEscape) finish(-1);
            else if (event.code == keyEnter || event.code == keyPadEnter)
                finish(int(m_buttons.size()) - 1);
            else if (m_field && event.code == keyV && (event.modifiers & USER_KEY_CTRL) &&
                     !(event.modifiers & (USER_KEY_ALT | USER_KEY_META))) {
                auto board = Pasteboard::createForCopyAndPaste(nullptr);
                auto text = board->readString("text/plain"_s);
                unsigned n = 0;
                while (n < text.length() && text[n] >= ' ') ++n;
                *m_field = makeString(*m_field, text.left(n));
                m_drawn = false;
            } else if (m_field && event.code == keyBackspace && !m_field->isEmpty()) {
                // A surrogate pair is one character.
                unsigned length = m_field->length();
                bool pair = length > 1 && ((*m_field)[length - 1] & 0xfc00) == 0xdc00 &&
                            ((*m_field)[length - 2] & 0xfc00) == 0xd800;
                *m_field = m_field->left(length - (pair ? 2 : 1));
                m_drawn = false;
            } else if (char character = m_field && !(event.modifiers & (USER_KEY_CTRL | USER_KEY_ALT |
                                                                       USER_KEY_META))
                                            ? typedCharacter(event)
                                            : 0) {
                // Control, Alt and Meta make shortcuts instead.
                *m_field = makeString(*m_field, character);
                m_drawn = false;
            }
            return;
        }
        if (event.type != USER_EVENT_POINTER) return;
        bool down = event.flags & USER_EVENT_DOWN;
        if (event.flags & USER_EVENT_CANCEL) press(noTarget);
        else if (down && event.code == 1) {
            press(target(width, height, event.x, event.y));
            if (m_pressed != noTarget) sos2_haptic_tap();
        } else if (!down && m_pressed != noTarget) {
            int released = target(width, height, event.x, event.y);
            int chosen = m_pressed;
            press(noTarget);
            if (released != chosen) return;
            // The field asks for the keyboard again, which may have been put
            // away.
            if (chosen == panelTarget) sos2_surface_keyboard(true);
            else finish(chosen == closeTarget ? -1 : chosen);
        }
    }

    void dismiss() final { finish(-1); }

private:
    // The buttons from the right, the last rightmost.
    SkIRect buttonRect(int width, int height, unsigned index) const {
        int right = width - margin;
        for (unsigned i = m_buttons.size() - 1; i > index; --i)
            right -= textButtonWidth(m_buttons[i]) + gap;
        int buttonWidth = textButtonWidth(m_buttons[index]);
        return SkIRect::MakeXYWH(right - buttonWidth, height - space - button, buttonWidth, button);
    }

    SkIRect fieldRect(int width, int height) const {
        int top = height - 2 * (space + button);
        return SkIRect::MakeLTRB(margin, top, std::max(margin + 1, width - margin), top + button);
    }

    int target(int width, int height, int x, int y) const {
        if (onCloseButton(width, x, y)) return closeTarget;
        for (unsigned i = 0; i < m_buttons.size(); ++i)
            if (buttonRect(width, height, i).makeOutset(gap / 2, gap / 2).contains(x, y)) return i;
        if (m_field && fieldRect(width, height).contains(x, y)) return panelTarget;
        return noTarget;
    }

    void press(int target) {
        if (target != m_pressed) m_drawn = false;
        m_pressed = target;
    }

    void finish(int button) {
        if (!isOpen()) return;
        openPanel = nullptr;
        if (m_field) sos2_surface_keyboard(false);
        auto text = m_field ? *std::exchange(m_field, std::nullopt) : String();
        if (auto answer = std::exchange(m_answer, nullptr)) answer(button, WTF::move(text));
    }

    String m_message;
    Vector<String> m_buttons; // left to right
    std::optional<String> m_field; // a prompt's
    Answer m_answer; // while open
    // A button's index, panelTarget for the field, closeTarget or noTarget:
    // what a press is on.
    int m_pressed = noTarget;
    bool m_drawn = false;
};

// Each its own panel: a script waits for a dialog, while a question may be
// left open.
MessagePanel &dialogPanel() {
    static auto *panel = new MessagePanel;
    return *panel;
}

MessagePanel &questionPanel() {
    static auto *panel = new MessagePanel;
    return *panel;
}

DialogResult lastDialog;
}

RefPtr<ColorChooser> createColorPicker(ColorChooserClient &client, const Color &color) {
    return ColorPicker::create(client, color);
}

RefPtr<DataListSuggestionPicker> createSuggestionPicker(DataListSuggestionsClient &client) {
    return SuggestionPicker::create(client);
}

void openFileChooser(FileChooser &chooser) { fileChooserPanel().open(chooser); }

void openDialog(DialogKind kind, const String &message, const String &defaultText) {
    lastDialog = {};
    Vector<String> buttons;
    switch (kind) {
    case DialogKind::Alert: buttons = {"OK"_s}; break;
    case DialogKind::Confirm:
    case DialogKind::Prompt: buttons = {"CANCEL"_s, "OK"_s}; break;
    case DialogKind::BeforeUnload: buttons = {"STAY"_s, "LEAVE"_s}; break;
    }
    std::optional<String> field;
    if (kind == DialogKind::Prompt) field = defaultText.isNull() ? emptyString() : defaultText;
    // Browsers ask before a page goes in their own words, not the page's.
    auto text = kind == DialogKind::BeforeUnload
                    ? String("Leave this page? Changes you made may not be saved."_s)
                    : message;
    dialogPanel().open(text, WTF::move(buttons), WTF::move(field), [kind](int button, String &&text) {
        // Each takes its last button as yes.
        bool accepted = button >= 0 && (kind == DialogKind::Alert || button == 1);
        lastDialog = {accepted, accepted ? WTF::move(text) : String()};
    });
}

bool dialogOpen() { return dialogPanel().showing(); }

DialogResult dialogResult() { return lastDialog; }

void askPermission(const String &question,
                   CompletionHandler<void(std::optional<bool>)> &&answered) {
    questionPanel().open(question, {"BLOCK"_s, "ALLOW"_s}, std::nullopt,
                         [answered = WTF::move(answered)](int button, String &&) mutable {
                             answered(button < 0 ? std::nullopt : std::optional(button == 1));
                         });
}

namespace Panel {
bool open() { return openPanel; }

bool stale() { return openPanel && !openPanel->drawn(); }

void draw(SkCanvas &canvas, int width, int height) {
    if (openPanel) openPanel->draw(canvas, width, height);
}

void handle(const user_event &event, int width, int height) {
    if (openPanel) openPanel->handle(event, width, height);
}

void dismiss() {
    if (openPanel) openPanel->dismiss();
}
}
}
