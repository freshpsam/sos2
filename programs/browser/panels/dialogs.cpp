#include "config.h"
#include "dialogs.h"
#include "panel.h"
#include <WebCore/FontCascade.h>
#include <WebCore/GraphicsContextSkia.h>
#include <WebCore/Pasteboard.h>
#include <WebCore/PasteboardContext.h>
#include <WebCore/StringTruncator.h>
#include <skia/core/SkCanvas.h>
#include <skia/core/SkPaint.h>
#include <wtf/text/MakeString.h>
#include <algorithm>
#include <cmath>
#include <sos2.h>
#include <sos2/us_keys.h>

namespace SOS2 {
using namespace WebCore;
using namespace Panel;

namespace {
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
                auto part =
                    StringTruncator::rightClipToCharacter(line, width, font, clipped, false);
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

    void open(Document *document, const String &message, Vector<String> &&buttons,
              std::optional<String> &&field, Answer &&answer) {
        // Asked again before an answer: the question before goes unanswered.
        finish(-1);
        // Before it takes the question: the panel it replaces tells its page,
        // whose script may meanwhile ask and be answered a dialog of its own.
        becomeOpen(document);
        m_message = message;
        m_buttons = WTF::move(buttons);
        m_field = WTF::move(field);
        m_answer = WTF::move(answer);
        if (m_field) sos2_surface_keyboard(true);
    }

    bool showing() const { return isOpen(); }

    void draw(SkCanvas &canvas, int width, int height) final {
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
            int caret = field.left() + textInset + int(std::ceil(textWidth)) + 1;
            canvas.drawIRect(
                SkIRect::MakeXYWH(caret, field.top() + gap, 2, field.height() - 2 * gap), paint);
        }
        // The message from the top, in the lines that fit left of the close
        // button; cut short, its last line ends in an ellipsis.
        auto text = SkIRect::MakeLTRB(margin, gap + (button - lineHeight) / 2,
                                      contentRight(width), bottom);
        bool more = false;
        auto lines =
            wrapText(m_message, text.width(), std::max(1, text.height() / lineHeight), more);
        for (unsigned i = 0; i < lines.size(); ++i) {
            auto line = lines[i];
            if (more && i + 1 == lines.size())
                line = StringTruncator::rightTruncate(makeString(line, u'\u2026'), text.width(),
                                                      font);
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
                panelChanged = true;
            } else if (m_field && event.code == keyBackspace && !m_field->isEmpty()) {
                // A surrogate pair is one character.
                unsigned length = m_field->length();
                bool pair = length > 1 && ((*m_field)[length - 1] & 0xfc00) == 0xdc00 &&
                            ((*m_field)[length - 2] & 0xfc00) == 0xd800;
                *m_field = m_field->left(length - (pair ? 2 : 1));
                panelChanged = true;
            } else if (char character =
                           m_field && !(event.modifiers &
                                        (USER_KEY_CTRL | USER_KEY_ALT | USER_KEY_META))
                               ? us_key_text(event.code, event.modifiers)
                               : 0) {
                // Control, Alt and Meta make shortcuts instead.
                *m_field = makeString(*m_field, character);
                panelChanged = true;
            }
            return;
        }
        int chosen = tapped(event, [&](int x, int y) { return target(width, height, x, y); });
        // The field asks for the keyboard again, which may have been put away.
        if (chosen == panelTarget) sos2_surface_keyboard(true);
        else if (chosen != noTarget) finish(chosen == closeTarget ? -1 : chosen);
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

void openDialog(const String &message, Vector<String> &&buttons, std::optional<String> &&field) {
    lastDialog = {};
    int last = int(buttons.size()) - 1;
    dialogPanel().open(nullptr, message, WTF::move(buttons), WTF::move(field),
                       [last](int button, String &&text) {
                           bool accepted = button == last;
                           lastDialog = {accepted, accepted ? WTF::move(text) : String()};
                       });
}

bool dialogOpen() { return dialogPanel().showing(); }

DialogResult dialogResult() { return lastDialog; }

void askPermission(Document *document, const String &question,
                   CompletionHandler<void(std::optional<bool>)> &&answered) {
    questionPanel().open(document, question, {"BLOCK"_s, "ALLOW"_s}, std::nullopt,
                         [answered = WTF::move(answered)](int button, String &&) mutable {
                             answered(button < 0 ? std::nullopt : std::optional(button == 1));
                         });
}
}
