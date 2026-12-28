#pragma once
// A colour control's chooser (ColorInputType), a panel (panel.h) that opens
// when the control is tapped: the control's datalist suggestions first, then
// twelve greys and five rows of twelve hues. A tap on a swatch chooses it and
// closes the panel; a tap on the close button closes it without a choice, as
// Escape does.
#include <wtf/Forward.h>

namespace WebCore {
class Color;
class ColorChooser;
class ColorChooserClient;
}

namespace SOS2 {
RefPtr<WebCore::ColorChooser> createColorPicker(WebCore::ColorChooserClient &,
                                                const WebCore::Color &);
}
