#pragma once
// A text field's datalist suggestions (TextFieldInputType), a panel (panel.h)
// that opens on a tap on the field in focus or on its arrow: a list, a row
// each, its value with its label after it, dragged or wheeled to scroll. A
// tap on a row chooses it and closes the panel, as an arrow and Enter do; a
// tap on the close button closes it without a choice, as Escape does.
#include <wtf/Forward.h>

namespace WebCore {
class DataListSuggestionPicker;
class DataListSuggestionsClient;
}

namespace SOS2 {
RefPtr<WebCore::DataListSuggestionPicker>
createSuggestionPicker(WebCore::DataListSuggestionsClient &);
}
