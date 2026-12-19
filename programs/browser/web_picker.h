#pragma once
// The browser's own panels over the page's whole view, as the side bar is
// its own (web_bar.h). WebCore asks the chrome client for them: a colour
// control's chooser when the control is tapped (ColorInputType), a text
// field's datalist suggestions on a tap on the field in focus or on its
// arrow (TextFieldInputType), a file control's chooser (FileInputType), and
// a script's dialogs. The notifications' permission question is one too
// (web_notifications.h). One shows at a time; a new one closes the one
// before, unanswered.
// The colour panel holds the control's datalist suggestions first, then
// twelve greys and five rows of twelve hues; the suggestions' panel a list,
// a row each, its value with its label after it, dragged or wheeled to
// scroll. A tap on a swatch or a row chooses it and closes the panel, as an
// arrow and Enter do in the list; a tap on the close button closes it
// without a choice, as Escape does.
// While a panel is open the page loop draws it in place of the page and
// gives it the view's pointer, key and wheel events; the page runs on,
// unseen, and shows again as it was when the panel closes.
#include <user_abi.h>
#include <optional>
#include <wtf/CompletionHandler.h>
#include <wtf/Forward.h>
#include <wtf/text/WTFString.h>

class SkCanvas;

namespace WebCore {
class Color;
class ColorChooser;
class ColorChooserClient;
class DataListSuggestionPicker;
class DataListSuggestionsClient;
class FileChooser;
}

namespace SOS2 {
RefPtr<WebCore::ColorChooser> createColorPicker(WebCore::ColorChooserClient &,
                                                const WebCore::Color &);
RefPtr<WebCore::DataListSuggestionPicker>
createSuggestionPicker(WebCore::DataListSuggestionsClient &);

// A file control's chooser (ChromeClient::runOpenPanel): the file system as
// the page sees it, from the folder it was last in (at first /data, the
// browser's own), folders first and ".." above them, a file's size after
// its name. A tap on a folder opens it. A control for one file takes the
// file tapped; one for several marks each file tapped, across folders,
// and its Choose button takes them; one for a folder (webkitdirectory)
// lists folders alone and takes the one open. Files the control does not
// accept are left out, unless their type is unknown here. Backspace goes
// up a folder.
void openFileChooser(WebCore::FileChooser &);

// A script's dialogs: alert(), confirm() and prompt(), and beforeunload's
// question before the page goes (ChromeClient).
enum class DialogKind : uint8_t { Alert, Confirm, Prompt, BeforeUnload };

// Opens a dialog over the view: the message, a prompt's field holding
// defaultText, and the buttons along the bottom (OK; Cancel and OK; Stay and
// Leave). Enter takes the last, Escape and the close button close it
// unaccepted. A prompt's field takes typed keys, and the touch keyboard is
// asked for while it is open; a tap on the field asks again. Its script
// waits for an answer (web_main.cpp): the page loop feeds the panel events
// until dialogOpen() is false, then reads dialogResult().
void openDialog(DialogKind, const WTF::String &message, const WTF::String &defaultText = {});
// Whether the dialog opened last is still open.
bool dialogOpen();
struct DialogResult {
    // OK or Leave; not Cancel, Stay, the close button or another panel.
    bool accepted = false;
    WTF::String text; // a prompt's field, when accepted
};
// What the dialog opened last closed with.
DialogResult dialogResult();

// A question with Block and Allow under it, answered on the main thread:
// true for Allow, false for Block, nothing when it closed otherwise.
void askPermission(const WTF::String &question,
                   WTF::CompletionHandler<void(std::optional<bool>)> &&);

namespace Panel {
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
}
}
