#pragma once

namespace WebCore {
class Document;
class FileChooser;
}

namespace SOS2 {
// A file control's chooser (ChromeClient::runOpenPanel), a panel (panel.h):
// the file system as the page sees it, from the folder it was last in (at
// first /data/downloads), folders first and ".." above them, a file's size
// after its name. A tap on a folder opens it. A control for one file takes the
// file tapped; one for several marks each file tapped, across folders,
// and its Choose button takes them; one for a folder (webkitdirectory)
// lists folders alone and takes the one open. Files the control does not
// accept are left out, unless their type is unknown here. Backspace goes
// up a folder.
void openFileChooser(WebCore::FileChooser &, WebCore::Document *);
}
