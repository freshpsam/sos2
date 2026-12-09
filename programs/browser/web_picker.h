#pragma once
// A colour control's chooser: a panel over the page's whole view, this
// program's own as the side bar is (web_bar.h). WebCore asks the chrome
// client for it when a colour control is tapped (ColorInputType). A tap on a
// swatch chooses that colour and closes the panel; a tap on its close button
// closes it without a choice, as Escape does. The control's datalist
// suggestions come first, then twelve greys and five rows of twelve hues.
// While the panel is open the page loop draws it in place of the page and
// gives it the view's pointer and key events; the page runs on, unseen, and
// shows again as it was when the panel closes.
#include <user_abi.h>
#include <wtf/Forward.h>

class SkCanvas;

namespace WebCore {
class Color;
class ColorChooser;
class ColorChooserClient;
}

namespace SOS2 {
RefPtr<WebCore::ColorChooser> createColorPicker(WebCore::ColorChooserClient &,
                                                const WebCore::Color &);

namespace ColorPanel {
bool open();
// Whether it no longer looks as it was last drawn.
bool stale();
// Draws it over the view, width by height pixels from the canvas's origin.
void draw(SkCanvas &, int width, int height);
// A pointer or key event of the view's, in its coordinates.
void handle(const user_event &, int width, int height);
}
}
