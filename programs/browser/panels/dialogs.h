#pragma once
// A script's dialogs and the permission question: panels (panel.h) with a
// message and buttons under it.
#include <optional>
#include <wtf/CompletionHandler.h>
#include <wtf/Forward.h>
#include <wtf/text/WTFString.h>

namespace WebCore {
class Document;
}

namespace SOS2 {
// Opens a script's dialog over the view (alert(), confirm(), prompt() and
// beforeunload's question, ChromeClient): the message, a prompt's field with
// its text, and the buttons along the bottom. Enter takes the last button,
// which means yes; Escape and the close button close it unaccepted. A
// prompt's field takes typed keys, and the touch keyboard is asked for while
// it is open; a tap on the field asks again. Its script waits for an answer
// (window.cpp): the page loop feeds the panel events until dialogOpen() is
// false, then reads dialogResult().
void openDialog(const WTF::String &message, WTF::Vector<WTF::String> &&buttons,
                std::optional<WTF::String> &&field = std::nullopt);
// Whether the dialog opened last is still open.
bool dialogOpen();
struct DialogResult {
    // OK or Leave; not Cancel, Stay, the close button or another panel.
    bool accepted = false;
    WTF::String text; // a prompt's field, when accepted
};
// What the dialog opened last closed with.
DialogResult dialogResult();

// A document's question with Block and Allow under it, answered on the main
// thread: true for Allow, false for Block, nothing when it closed otherwise.
void askPermission(WebCore::Document *, const WTF::String &question,
                   WTF::CompletionHandler<void(std::optional<bool>)> &&);
}
