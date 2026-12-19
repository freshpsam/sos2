#include "config.h"
#include "SwitchAdwaita.h"

#if USE(THEME_ADWAITA)

#include "AnimationUtilities.h"
#include "ColorBlending.h"
#include "GraphicsContextStateSaver.h"
#include "SwitchPart.h"

namespace WebCore {
using namespace WebCore::Adwaita;

SwitchAdwaita::SwitchAdwaita(ControlPart& part, ControlFactoryAdwaita& controlFactory)
    : ControlAdwaita(part, controlFactory)
{
}

void SwitchAdwaita::draw(GraphicsContext& context, const FloatRoundedRect& borderRect, float, const ControlStyle& style)
{
    RefPtr part = dynamicDowncast<SwitchPart>(m_owningPart.get());
    if (!part)
        return;
    GraphicsContextStateSaver stateSaver(context);

    bool dark = style.states.contains(ControlStyle::State::DarkAppearance);
    bool enabled = style.states.contains(ControlStyle::State::Enabled);
    bool hovered = enabled && style.states.contains(ControlStyle::State::Hovered);
    // How far on the thumb is: the part's progress runs towards its state,
    // and is whole while it does not move (this theme does not animate it).
    float on = part->isOn() ? part->progress() : 1 - part->progress();
    if (style.states.contains(ControlStyle::State::InlineFlippedWritingMode))
        on = 1 - on;

    Color accent = accentColor(style);
    Color off = dark ? (hovered ? toggleBorderHoveredColorDark : toggleBorderColorDark)
        : (hovered ? toggleBorderHoveredColorLight : toggleBorderColorLight);

    if (!enabled)
        context.beginTransparencyLayer(disabledOpacity);

    FloatRect track = borderRect.rect();
    float radius = track.height() / 2;
    Path path;
    path.addRoundedRect(track, { radius, radius });
    context.setFillColor(blend(off, accent, BlendingContext { on }));
    context.fillPath(path);

    // The thumb, a ninth of the track's height in from its edges.
    float inset = std::max(1.0f, std::round(track.height() / 9));
    float diameter = std::max(0.0f, track.height() - 2 * inset);
    float travel = std::max(0.0f, track.width() - 2 * inset - diameter);
    FloatRect thumb { track.x() + inset + travel * on, track.y() + inset, diameter, diameter };
    path.clear();
    path.addEllipseInRect(thumb);
    context.setFillColor(dark ? Color(sliderThumbBackgroundColorDark) : Color(sliderThumbBackgroundColorLight));
    context.fillPath(path);

    if (style.states.contains(ControlStyle::State::Focused))
        paintFocus(context, track, toggleFocusOffset, focusColor(accent), PaintRounded::Yes);

    if (!enabled)
        context.endTransparencyLayer();
}

} // namespace WebCore

#endif // USE(THEME_ADWAITA)
