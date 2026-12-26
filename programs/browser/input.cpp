#include "config.h"
#include "input.h"
#include "scale.h"
#include "window.h"
#include <WebCore/Document.h>
#include <WebCore/DocumentPage.h>
#include <WebCore/DocumentView.h>
#include <WebCore/DOMPasteAccess.h>
#include <WebCore/DateComponents.h>
#include <WebCore/Editor.h>
#include <WebCore/EditorClient.h>
#include <WebCore/EventHandler.h>
#include <WebCore/HandleUserInputEventResult.h>
#include <WebCore/FrameDestructionObserverInlines.h>
#include <WebCore/FocusController.h>
#include <WebCore/HTMLFormControlElement.h>
#include <WebCore/HTMLInputElement.h>
#include <WebCore/HitTestResult.h>
#include <WebCore/KeyboardEvent.h>
#include <WebCore/LocalFrame.h>
#include <WebCore/LocalFrameInlines.h>
#include <WebCore/NodeInlinesLight.h>
#include <WebCore/LocalFrameView.h>
#include <WebCore/Node.h>
#include <WebCore/NodeDocument.h>
#include <WebCore/Page.h>
#include <WebCore/PageConfiguration.h>
#include <WebCore/PlatformKeyboardEvent.h>
#include <WebCore/PlatformMouseEvent.h>
#include <WebCore/PlatformTouchEvent.h>
#include <WebCore/PlatformTouchPoint.h>
#include <WebCore/PlatformWheelEvent.h>
#include <WebCore/PointerCaptureController.h>
#include <WebCore/RemoteFrameGeometryTransformer.h>
#include <WebCore/ScreenOrientationManager.h>
#include <WebCore/ScrollingCoordinatorTypes.h>
#include <WebCore/UndoStep.h>
#include <wtf/HexNumber.h>
#include <wtf/text/MakeString.h>
#include <sos2.h>
#include <sos2/us_keys.h>

namespace SOS2 {
using namespace WebCore;
using namespace WTF;

// WebKit keeps input methods away from password fields (outside its GTK and
// WPE ports), but here the keyboard is the only way to type into one. It
// types a date or time control's digits too, into the fields of its
// user-agent shadow tree.
static bool needsKeyboard(Element *element) {
    if (!element) return false;
    if (element->isInUserAgentShadowTree())
        if (auto *host = dynamicDowncast<HTMLInputElement>(element->shadowHost())) element = host;
    auto *input = dynamicDowncast<HTMLInputElement>(element);
    bool typed =
        input && (input->isPasswordField() || input->dateType() != DateComponentsType::Invalid);
    if (!typed && !element->shouldUseInputMethod()) return false;
    if (auto *control = dynamicDowncast<HTMLFormControlElement>(element))
        return control->isMutable();
    return true;
}

// The focused frame's focused element: a field in an iframe has the focus
// there, while the page's own document knows only the iframe.
static Element *focusedElement(Page &page) {
    RefPtr frame = page.focusController().focusedOrMainFrame();
    RefPtr document = frame ? frame->document() : nullptr;
    return document ? document->focusedElement() : nullptr;
}

// Whether the touch keyboard is up for a field of the page in front, as far
// as this process knows: the keyboard's own key puts it away unasked.
static bool fieldKeyboard;

static void showKeyboardFor(Element *element) {
    fieldKeyboard = needsKeyboard(element);
    sos2_surface_keyboard(fieldKeyboard);
}

void settleKeyboard() {
    auto *page = pageInFront();
    if (fieldKeyboard && !(page && needsKeyboard(focusedElement(*page)))) showKeyboardFor(nullptr);
}

static OptionSet<PlatformEvent::Modifier> modifiers(unsigned bits) {
    OptionSet<PlatformEvent::Modifier> result;
    if (bits & USER_KEY_SHIFT) result.add(PlatformEvent::Modifier::ShiftKey);
    if (bits & USER_KEY_CTRL) result.add(PlatformEvent::Modifier::ControlKey);
    if (bits & USER_KEY_ALT) result.add(PlatformEvent::Modifier::AltKey);
    if (bits & USER_KEY_META) result.add(PlatformEvent::Modifier::MetaKey);
    if (bits & USER_KEY_CAPS_LOCK) result.add(PlatformEvent::Modifier::CapsLockKey);
    return result;
}

// US physical layout. Named keys retain their DOM key/code and native location;
// text is produced only for printable keys and handled by WebKit's editor.
static PlatformKeyboardEvent keyboardEvent(const user_event &event) {
    struct Named {
        unsigned scan;
        ASCIILiteral key, code, identifier;
        unsigned vk;
        char text;
    };

    static constexpr Named named[] = {
        {1, "Escape"_s, "Escape"_s, "U+001B"_s, 27, 0},
        {14, "Backspace"_s, "Backspace"_s, "U+0008"_s, 8, 0},
        {15, "Tab"_s, "Tab"_s, "U+0009"_s, 9, '\t'},
        {28, "Enter"_s, "Enter"_s, "Enter"_s, 13, '\r'},
        {96, "Enter"_s, "NumpadEnter"_s, "Enter"_s, 13, '\r'},
        {29, "Control"_s, "ControlLeft"_s, "Control"_s, 17, 0},
        {97, "Control"_s, "ControlRight"_s, "Control"_s, 17, 0},
        {42, "Shift"_s, "ShiftLeft"_s, "Shift"_s, 16, 0},
        {54, "Shift"_s, "ShiftRight"_s, "Shift"_s, 16, 0},
        {56, "Alt"_s, "AltLeft"_s, "Alt"_s, 18, 0},
        {100, "Alt"_s, "AltRight"_s, "Alt"_s, 18, 0},
        {125, "Meta"_s, "MetaLeft"_s, "Meta"_s, 91, 0},
        {126, "Meta"_s, "MetaRight"_s, "Meta"_s, 92, 0},
        {58, "CapsLock"_s, "CapsLock"_s, "CapsLock"_s, 20, 0},
        {69, "NumLock"_s, "NumLock"_s, "NumLock"_s, 144, 0},
        {102, "Home"_s, "Home"_s, "Home"_s, 36, 0},
        {103, "ArrowUp"_s, "ArrowUp"_s, "Up"_s, 38, 0},
        {104, "PageUp"_s, "PageUp"_s, "PageUp"_s, 33, 0},
        {105, "ArrowLeft"_s, "ArrowLeft"_s, "Left"_s, 37, 0},
        {106, "ArrowRight"_s, "ArrowRight"_s, "Right"_s, 39, 0},
        {107, "End"_s, "End"_s, "End"_s, 35, 0},
        {108, "ArrowDown"_s, "ArrowDown"_s, "Down"_s, 40, 0},
        {109, "PageDown"_s, "PageDown"_s, "PageDown"_s, 34, 0},
        {110, "Insert"_s, "Insert"_s, "Insert"_s, 45, 0},
        {111, "Delete"_s, "Delete"_s, "U+007F"_s, 46, 0},
    };

    static constexpr struct {
        unsigned scan;
        ASCIILiteral code;
        unsigned vk;
    } punctuation[] = {
        {12, "Minus"_s, 189},          {13, "Equal"_s, 187},          {26, "BracketLeft"_s, 219},
        {27, "BracketRight"_s, 221},   {39, "Semicolon"_s, 186},      {40, "Quote"_s, 222},
        {41, "Backquote"_s, 192},      {43, "Backslash"_s, 220},      {51, "Comma"_s, 188},
        {52, "Period"_s, 190},         {53, "Slash"_s, 191},          {57, "Space"_s, 32},
        {55, "NumpadMultiply"_s, 106}, {74, "NumpadSubtract"_s, 109}, {78, "NumpadAdd"_s, 107},
        {83, "NumpadDecimal"_s, 110},  {98, "NumpadDivide"_s, 111},
    };

    String key = "Unidentified"_s, code = "Unidentified"_s, identifier;
    unsigned vk = 0, scan = event.code;
    char text = us_key_text(scan, event.modifiers), plain = us_key_text(scan, 0);
    bool pad = scan == 55 || (scan >= 71 && scan <= 83) || scan == 96 || scan == 98;
    if (plain) {
        char upper = toASCIIUpper(plain);
        if (isASCIIUpper(upper)) {
            code = makeString("Key"_s, upper);
            vk = upper;
        } else if (isASCIIDigit(plain)) {
            code = makeString(pad ? "Numpad"_s : "Digit"_s, plain);
            vk = pad ? 96 + plain - '0' : plain;
        } else {
            for (auto &item : punctuation)
                if (item.scan == scan) {
                    code = item.code;
                    vk = item.vk;
                    break;
                }
        }
        key = makeString(text);
        identifier = makeString("U+"_s, hex(upper, 4));
    } else {
        for (auto &item : named)
            if (item.scan == scan) {
                key = item.key;
                code = item.code;
                identifier = item.identifier;
                vk = item.vk;
                text = item.text;
                break;
            }
        unsigned function = scan >= 59 && scan <= 68 ? scan - 58
                            : scan == 87             ? 11
                            : scan == 88             ? 12
                                                     : 0;
        if (function) {
            key = code = identifier = makeString('F', function);
            vk = 111 + function;
        }
    }
    String value = text ? makeString(text) : emptyString();
    bool pressed = event.flags & USER_EVENT_DOWN;
    return {pressed ? PlatformEvent::Type::KeyDown : PlatformEvent::Type::KeyUp,
            pressed ? value : emptyString(),
            pressed ? value : emptyString(),
            key,
            code,
            identifier,
            static_cast<int>(vk),
            !!(event.flags & USER_EVENT_REPEAT),
            pad,
            false,
            modifiers(event.modifiers),
            MonotonicTime::now()};
}

class NativeEditorClient final : public EditorClient {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(NativeEditorClient);
    WTF_OVERRIDE_DELETE_FOR_CHECKED_PTR(NativeEditorClient);
    UniqueRef<EditorClient> fallback;
    Vector<Ref<UndoStep>> undoSteps, redoSteps;
    bool redoing = false;

    static void clear(Vector<Ref<UndoStep>> &steps) {
        while (!steps.isEmpty()) {
            auto step = steps.takeLast();
            step->didRemoveFromUndoManager();
        }
    }

    static void append(Vector<Ref<UndoStep>> &steps, UndoStep &step) {
        if (steps.size() == 100) {
            auto old = steps[0].copyRef();
            steps.removeAt(0);
            old->didRemoveFromUndoManager();
        }
        steps.append(step);
    }

public:
    explicit NativeEditorClient(UniqueRef<EditorClient> &&fallback)
        : fallback(WTF::move(fallback)) { }

    ~NativeEditorClient() { clearUndoRedoOperations(); }

    bool shouldDeleteRange(const std::optional<SimpleRange> &) final { return true; }

    bool smartInsertDeleteEnabled() final { return false; }

    bool isSelectTrailingWhitespaceEnabled() const final { return false; }

    bool isContinuousSpellCheckingEnabled() final { return false; }

    void toggleContinuousSpellChecking() final { }

    bool isGrammarCheckingEnabled() final { return false; }

    void toggleGrammarChecking() final { }

    int spellCheckerDocumentTag() final { return -1; }

    bool shouldBeginEditing(const SimpleRange &) final { return true; }

    bool shouldEndEditing(const SimpleRange &) final { return true; }

    bool shouldInsertNode(Node &, const std::optional<SimpleRange> &, EditorInsertAction) final {
        return true;
    }

    bool shouldInsertText(const String &, const std::optional<SimpleRange> &,
                          EditorInsertAction) final {
        return true;
    }

    bool shouldChangeSelectedRange(const std::optional<SimpleRange> &,
                                   const std::optional<SimpleRange> &, Affinity, bool) final {
        return true;
    }

    bool shouldApplyStyle(const StyleProperties &, const std::optional<SimpleRange> &) final {
        return true;
    }

    void didApplyStyle() final { }

    bool shouldMoveRangeAfterDelete(const SimpleRange &, const SimpleRange &) final { return true; }

    void didBeginEditing() final { }

    void respondToChangedContents() final { }

    void respondToChangedSelection(LocalFrame *) final { }

    void didEndUserTriggeredSelectionChanges() final { }

    void updateEditorStateAfterLayoutIfEditabilityChanged() final { }

    void didEndEditing() final { }

    void willWriteSelectionToPasteboard(const std::optional<SimpleRange> &) final { }

    void didWriteSelectionToPasteboard() final { }

    void getClientPasteboardData(const std::optional<SimpleRange> &,
                                 Vector<std::pair<String, RefPtr<SharedBuffer>>> &) final { }

    DOMPasteAccessResponse requestDOMPasteAccess(DOMPasteAccessCategory, FrameIdentifier,
                                                 const String &) final {
        return DOMPasteAccessResponse::DeniedForGesture;
    }

    void discardedComposition(const Document &) final { }

    void canceledComposition() final { }

    void didUpdateComposition() final { }

    void registerUndoStep(UndoStep &step) final {
        if (!redoing) clear(redoSteps);
        append(undoSteps, step);
    }

    void registerRedoStep(UndoStep &step) final { append(redoSteps, step); }

    void clearUndoRedoOperations() final {
        clear(undoSteps);
        clear(redoSteps);
    }

    bool canCopyCut(LocalFrame *, bool allowed) const final { return allowed; }

    bool canPaste(LocalFrame *, bool allowed) const final { return allowed; }

    bool canUndo() const final { return !undoSteps.isEmpty(); }

    bool canRedo() const final { return !redoSteps.isEmpty(); }

    void undo() final {
        if (canUndo()) {
            auto step = undoSteps.takeLast();
            step->unapply();
        }
    }

    void redo() final {
        if (canRedo()) {
            auto step = redoSteps.takeLast();
            redoing = true;
            step->reapply();
            redoing = false;
        }
    }

    void handleKeyboardEvent(KeyboardEvent &event) final {
        if (!event.isTrusted() || event.defaultPrevented()) return;
        auto *native = event.underlyingPlatformEvent();
        auto *node = dynamicDowncast<Node>(event.target());
        RefPtr frame = node ? node->document().frame() : nullptr;
        if (!native || !frame) return;
        auto &editor = frame->editor();
        String command;
        bool raw = native->type() == PlatformEvent::Type::RawKeyDown;
        bool control = event.ctrlKey() || event.metaKey(), shift = event.shiftKey();
        if (raw) {
            auto key = event.key();
            if (control && !event.altKey()) {
                switch (native->windowsVirtualKeyCode()) {
                    case 'A': command = "SelectAll"_s; break;
                    case 'C': command = "Copy"_s; break;
                    case 'X': command = "Cut"_s; break;
                    case 'V': command = "Paste"_s; break;
                    case 'Z': command = shift ? "Redo"_s : "Undo"_s; break;
                    case 'Y': command = "Redo"_s; break;
                }
            }
            if (command.isEmpty() && editor.canEdit() && !event.altKey()) {
                if (key == "Backspace"_s)
                    command = control ? "DeleteWordBackward"_s : "DeleteBackward"_s;
                else if (key == "Delete"_s)
                    command = control ? "DeleteWordForward"_s : "DeleteForward"_s;
                else {
                    if (key == "ArrowLeft"_s) command = control ? "MoveWordLeft"_s : "MoveLeft"_s;
                    else if (key == "ArrowRight"_s)
                        command = control ? "MoveWordRight"_s : "MoveRight"_s;
                    else if (key == "ArrowUp"_s) command = "MoveUp"_s;
                    else if (key == "ArrowDown"_s) command = "MoveDown"_s;
                    else if (key == "Home"_s)
                        command =
                            control ? "MoveToBeginningOfDocument"_s : "MoveToBeginningOfLine"_s;
                    else if (key == "End"_s)
                        command = control ? "MoveToEndOfDocument"_s : "MoveToEndOfLine"_s;
                    if (shift && !command.isEmpty())
                        command = makeString(command, "AndModifySelection"_s);
                }
            }
        } else if (native->type() == PlatformEvent::Type::Char && editor.canEdit() && !control &&
                   !event.altKey()) {
            if (event.key() == "Enter"_s) command = shift ? "InsertLineBreak"_s : "InsertNewline"_s;
            else if (!native->text().isEmpty() && native->text()[0] >= 32 &&
                     editor.insertText(native->text(), &event))
                event.setDefaultHandled();
        }
        if (!command.isEmpty() && editor.command(command).execute(&event))
            event.setDefaultHandled();
    }

    void handleInputMethodKeydown(KeyboardEvent &) final { }

    void textFieldDidBeginEditing(Element &) final { }

    void textFieldDidEndEditing(Element &) final { }

    void textDidChangeInTextField(Element &) final { }

    bool doTextFieldCommandFromEvent(Element &, KeyboardEvent *) final { return false; }

    void textWillBeDeletedInTextField(Element &) final { }

    void textDidChangeInTextArea(Element &) final { }

    void overflowScrollPositionChanged() final { }

    void subFrameScrollPositionChanged() final { }

    TextCheckerClient *textChecker() final { return fallback->textChecker(); }

    void updateSpellingUIWithGrammarString(const String &, const GrammarDetail &) final { }

    void updateSpellingUIWithMisspelledWord(const String &) final { }

    void showSpellingUI(bool) final { }

    bool spellingUIIsShowing() final { return false; }

    // A field that takes the focus raises the keyboard, in the window in
    // front alone.
    void setInputMethodState(Element *element) final {
        if (needsKeyboard(element) && element->document().page() == pageInFront())
            showKeyboardFor(element);
        else settleKeyboard();
    }

    bool performTwoStepDrop(DocumentFragment &, const SimpleRange &, bool) final { return false; }
};

// screen.orientation: every SOS2 screen is landscape, the phones' and the
// tablet's panels turned (the desktop's landscape layout), and never turns,
// so the orientation never changes and no lock can turn it.
class FixedOrientation final : public ScreenOrientationManager,
                               public RefCounted<FixedOrientation> {
public:
    void ref() const final { RefCounted::ref(); }
    void deref() const final { RefCounted::deref(); }

private:
    ScreenOrientationType currentOrientation() final {
        return ScreenOrientationType::LandscapePrimary;
    }
    void lock(ScreenOrientationLockType type,
              CompletionHandler<void(std::optional<Exception> &&)> &&completion) final {
        using enum ScreenOrientationLockType;
        if (type == Any || type == Natural || type == Landscape || type == LandscapePrimary)
            completion(std::nullopt);
        else completion(Exception{ExceptionCode::NotSupportedError});
    }
    void unlock() final { }
    void addObserver(ScreenOrientationManagerObserver &) final { }
    void removeObserver(ScreenOrientationManagerObserver &) final { }
};

void configureInput(PageConfiguration &configuration) {
    configuration.editorClient =
        makeUniqueRef<NativeEditorClient>(WTF::move(configuration.editorClient));
    static NeverDestroyed<Ref<FixedOrientation>> orientation(adoptRef(*new FixedOrientation));
    configuration.screenOrientationManager = orientation.get().get();
}

class PointerEvent final : public PlatformMouseEvent {
public:
    PointerEvent(DoublePoint point, Type type, bool pressed, unsigned clicks,
                 OptionSet<Modifier> modifiers)
        : PlatformMouseEvent(point, point,
                             pressed || type == Type::MouseReleased ? MouseButton::Left
                                                                    : MouseButton::None,
                             type, clicks, modifiers, MonotonicTime::now(), 0,
                             SyntheticClickType::NoTap, MouseEventInputSource::UserDriven) {
        m_buttons = pressed ? 1 : 0;
    }
};

// The finger as WebKit's ports hand touches to WebCore (WebKit2's
// WebEventConversion.cpp): one point, the same identifier for the whole
// gesture, at its viewport position, with a fingertip's radius.
class FingerPoint final : public PlatformTouchPoint {
public:
    FingerPoint(DoublePoint point, State state) {
        m_id = 1;
        m_state = state;
        m_screenPos = point;
        m_pos = point;
        m_radius = {8, 8};
        m_rotationAngle = 0;
        m_twist = 0;
        m_force = state == TouchReleased || state == TouchCancelled ? 0 : 1;
    }
};

class FingerEvent final : public PlatformTouchEvent {
public:
    FingerEvent(DoublePoint point, Type type, PlatformTouchPoint::State state) {
        m_type = type;
        m_timestamp = MonotonicTime::now();
        m_touchPoints.append(FingerPoint(point, state));
    }
};

/* Pages hear the finger as a phone's browser tells them: touchstart when it
 * lands, touchmove as it moves, touchend when it lifts, and the mouse events
 * and click of a tap only after that. Sites written for phones listen for
 * these; YouTube's mobile player, for one, lets a video start with sound
 * only after a touch. True when the page cancelled the event. */
bool Input::touch(Touch kind, IntPoint point) {
    RefPtr frame = page.localMainFrame();
    if (!frame) return false;
    static constexpr std::pair<PlatformEvent::Type, PlatformTouchPoint::State> kinds[] = {
        {PlatformEvent::Type::TouchStart, PlatformTouchPoint::TouchPressed},
        {PlatformEvent::Type::TouchMove, PlatformTouchPoint::TouchMoved},
        {PlatformEvent::Type::TouchEnd, PlatformTouchPoint::TouchReleased},
        {PlatformEvent::Type::TouchCancel, PlatformTouchPoint::TouchCancelled}};
    auto [type, state] = kinds[static_cast<unsigned>(kind)];
    touchPoint = point;
    touching = kind == Touch::Start || kind == Touch::Move;
    // WebCore takes the element a touchstart hits as found, and a document
    // without a root element (after document.open(), or a script removing
    // it) hits none. Such a document hears no touch: its touchmove and
    // touchend then find no target either.
    RefPtr document = frame->document();
    if (kind == Touch::Start && (!document || !document->documentElement())) return false;
    auto cancelled =
        frame->eventHandler().handleTouchEvent(FingerEvent(DoublePoint(point), type, state));
    return cancelled && *cancelled;
}

// A finger held still for half a second selects the word under it, and then
// extends the selection by words as it moves, as a double click and a drag
// do with a mouse; the side bar's Copy takes it (panels/bar.h). Its release
// clicks nothing. Not a press the page took (it cancelled the touch), nor
// one that scrolls.
void Input::held() {
    RefPtr frame = page.localMainFrame();
    if (!frame || !tracking || scrolling || nativeDrag || touchHeld) return;
    tracking = false;
    clicks = 0;
    pointerPoint = pressPoint;
    auto &handler = frame->eventHandler();
    PointerEvent press(DoublePoint(pressPoint), PlatformEvent::Type::MousePressed, true, 2, {});
    handler.handleMousePressEvent(press);
    handler.invalidateClick();
    down = true;
}

void Input::cancelPointer() {
    ++*holdGeneration;
    if (touching) touch(Touch::Cancel, touchPoint);
    if (down) {
        if (RefPtr frame = page.localMainFrame()) {
            auto &handler = frame->eventHandler();
            handler.invalidateClick();
            page.pointerCaptureController().cancelPointer(mousePointerID, pointerPoint);
            PointerEvent cancel({-100, -100}, PlatformEvent::Type::MouseReleased, false, 0, {});
            handler.handleMouseReleaseEvent(cancel);
        }
        // SOS2 currently exposes one pointer. Drop its cancelled capture state
        // so the next physical press starts a new gesture, even with no hit
        // target for the cleanup mouse release outside the viewport.
        page.pointerCaptureController().reset();
    }
    down = tracking = scrolling = nativeDrag = touchHeld = touchCancelled = false;
    clicks = 0;
}

// Presses within half a second near the last one count up to three.
void Input::countClick(const IntPoint &point) {
    auto now = MonotonicTime::now(), last = std::exchange(lastClick, now);
    auto moved = point - std::exchange(lastPoint, point);
    bool again = now - last < 500_ms && abs(moved.width()) <= 4 && abs(moved.height()) <= 4;
    clicks = again ? clicks % 3 + 1 : 1;
}

void Input::wheel(const PlatformWheelEvent &event) {
    if (RefPtr frame = page.localMainFrame())
        frame->eventHandler().handleWheelEvent(
            event, {WheelEventProcessingSteps::SynchronousScrolling,
                    WheelEventProcessingSteps::BlockingDOMEventDispatch});
}

void Input::resizeViewport(int width, int height) {
    RefPtr frame = page.localMainFrame();
    if (!frame || !frame->view() || !frame->document() || width != frame->view()->width() ||
        height < 1 || height > int(USER_SURFACE_HEIGHT) || height == frame->view()->height())
        return;
    frame->view()->resize(width, height);
    frame->document()->updateLayoutIgnorePendingStylesheets();
    if (auto *element = focusedElement(page); needsKeyboard(element))
        element->scrollIntoViewIfNeeded(false);
}

void Input::handle(const user_event &event) {
    // The rows in view, while the surface is on screen (main.cpp).
    if (event.type == USER_EVENT_SURFACE) {
        resizeViewport(event.x, event.y);
        return;
    }
    auto mods = modifiers(event.modifiers);
    PlatformKeyboardEvent::setCurrentModifierState(mods);
    if (event.type == USER_EVENT_FOCUS || event.type == USER_EVENT_RESET) {
        // Blur first, then cancel the gesture outside the page: never release a
        // held Space or pointer over a newly focused button after input loss.
        page.focusController().setFocused(false);
        page.focusController().setActive(false);
        cancelPointer();
        if (event.flags & USER_EVENT_FOCUSED) {
            page.focusController().setActive(true);
            page.focusController().setFocused(true);
        }
        return;
    }
    if (event.type == USER_EVENT_POINTER) {
        if (event.flags & USER_EVENT_CANCEL) {
            cancelPointer();
            return;
        }
        bool pressed = event.flags & USER_EVENT_DOWN;
        IntPoint point(event.x, event.y);
        if (pressed && event.code == 1) {
            // A press ends any gesture still open, then starts its own.
            if (touching) touch(Touch::Cancel, touchPoint);
            touchHeld = touchCancelled = touch(Touch::Start, point);
        } else if (touching && (!pressed || point != touchPoint)) {
            // Cancelling a touchmove before the page scrolls keeps it from
            // scrolling, as a tap's jitter may move it; cancelling touchend,
            // like touchstart, from clicking.
            bool cancelled = touch(pressed ? Touch::Move : Touch::End, point);
            if (cancelled && pressed && !scrolling) touchHeld = true;
            if (cancelled && !pressed) touchCancelled = true;
        }
        RefPtr frame = page.localMainFrame();
        if (!frame || !frame->view()) return;
        auto &handler = frame->eventHandler();
        if (pressed && event.code == 1) {
            tracking = true;
            scrolling = false;
            pressPoint = dragPoint = point;
            nativeDrag = frame->view()->scrollbarAtPoint(point) ||
                         handler
                             .hitTestResultAtPoint(
                                 frame->view()->windowToContents(point),
                                 {HitTestRequest::Type::ReadOnly, HitTestRequest::Type::Active})
                             .scrollbar();
            if (!nativeDrag) {
                // Its window may close meanwhile, and the count with it.
                RunLoop::mainSingleton().dispatchAfter(
                    500_ms, [this, count = std::weak_ptr(holdGeneration),
                             generation = ++*holdGeneration] {
                        if (auto now = count.lock(); now && *now == generation) held();
                    });
                return;
            }
        }
        if (tracking && !nativeDrag) {
            // Wait until release to deliver a tap. Crossing the drag threshold
            // pans content without clicking a link, selecting text, or opening
            // the keyboard for a field underneath the initial press.
            if (abs(point.x() - pressPoint.x()) > 6 || abs(point.y() - pressPoint.y()) > 6)
                scrolling = true;
            if (scrolling) {
                // In whole steps of the surface's pixels (SOS2::scrollStep);
                // the rest waits for the finger's next move.
                int step = SOS2::scrollStep;
                int stepX = (point.x() - dragPoint.x()) / step * step,
                    stepY = (point.y() - dragPoint.y()) / step * step;
                float dx = stepX, dy = stepY;
                if ((dx || dy) && !touchHeld) {
                    wheel({pressPoint, pressPoint, dx, dy, dx / 48, dy / 48,
                           PlatformWheelEventGranularity::ScrollByPixelWheelEvent, false, false,
                           false, false});
                    dragPoint.move(stepX, stepY);
                }
                if (!pressed) {
                    tracking = scrolling = touchHeld = touchCancelled = false;
                    clicks = 0;
                }
                return;
            }
            if (pressed) return;
            tracking = touchHeld = false;
            if (std::exchange(touchCancelled, false)) {
                clicks = 0;
                return;
            }
            countClick(point);
            PointerEvent tap(DoublePoint(point), PlatformEvent::Type::MousePressed, true, clicks,
                             mods);
            handler.handleMousePressEvent(tap);
            PointerEvent release(DoublePoint(point), PlatformEvent::Type::MouseReleased, false,
                                 clicks, mods);
            handler.handleMouseReleaseEvent(release);
            showKeyboardFor(focusedElement(page));
            return;
        }
        // Only an explicit press can begin a gesture after a focus/reset or
        // boundary cancellation; held motion cannot resurrect the old drag.
        if (pressed && !down && event.code != 1) return;
        auto type = pressed == down ? PlatformEvent::Type::MouseMoved
                    : pressed       ? PlatformEvent::Type::MousePressed
                                    : PlatformEvent::Type::MouseReleased;
        pointerPoint = point;
        if (type == PlatformEvent::Type::MousePressed) countClick(point);
        PointerEvent mouse(DoublePoint(point), type, pressed,
                           type == PlatformEvent::Type::MouseMoved ? 0 : clicks, mods);
        if (type == PlatformEvent::Type::MousePressed) {
            handler.handleMousePressEvent(mouse);
            // Tapping an already-focused field also reopens a dismissed keyboard.
            showKeyboardFor(focusedElement(page));
        } else if (type == PlatformEvent::Type::MouseReleased)
            handler.handleMouseReleaseEvent(mouse);
        else handler.mouseMoved(mouse);
        down = pressed;
        if (!pressed) tracking = nativeDrag = touchHeld = touchCancelled = false;
    } else if (event.type == USER_EVENT_KEY && page.focusController().isFocused()) {
        auto key = keyboardEvent(event);
        if (RefPtr frame = page.focusController().focusedOrMainFrame())
            frame->eventHandler().keyEvent(key);
    } else if (event.type == USER_EVENT_WHEEL) {
        // Virtio vertical ticks are positive upward; WebKit platform deltas use
        // that sign, then expose the opposite sign in DOM WheelEvent.deltaY.
        float dx = -event.delta_x * 48.0f, dy = event.delta_y * 48.0f;
        if (event.modifiers & USER_KEY_SHIFT) std::swap(dx, dy);
        wheel(PlatformWheelEvent({event.x, event.y}, {event.x, event.y}, dx, dy, -event.delta_x,
                                 event.delta_y,
                                 PlatformWheelEventGranularity::ScrollByPixelWheelEvent,
                                 event.modifiers & USER_KEY_SHIFT, event.modifiers & USER_KEY_CTRL,
                                 event.modifiers & USER_KEY_ALT, event.modifiers & USER_KEY_META));
    }
}
}
