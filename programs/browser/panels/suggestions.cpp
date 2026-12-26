#include "config.h"
#include "suggestions.h"
#include "panel.h"
#include <WebCore/DataListSuggestionInformation.h>
#include <WebCore/DataListSuggestionPicker.h>
#include <WebCore/DataListSuggestionsClient.h>
#include <WebCore/FontCascade.h>
#include <WebCore/StringTruncator.h>
#include <wtf/MainThread.h>
#include <wtf/RefCounted.h>

namespace SOS2 {
using namespace WebCore;
using namespace Panel;

namespace {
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
}

RefPtr<DataListSuggestionPicker> createSuggestionPicker(DataListSuggestionsClient &client) {
    return SuggestionPicker::create(client);
}
}
