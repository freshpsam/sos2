#pragma once

#include "ControlAdwaita.h"

namespace WebCore {

// <input type=checkbox switch>, which WebKit's Adwaita theme leaves
// unpainted: a rounded track, the accent colour while on, and a round thumb
// at its on or off end, as GTK's switch.
class SwitchAdwaita final : public ControlAdwaita {
public:
    SwitchAdwaita(ControlPart&, ControlFactoryAdwaita&);

    void draw(GraphicsContext&, const FloatRoundedRect& borderRect, float deviceScaleFactor, const ControlStyle&) final;
};

} // namespace WebCore
