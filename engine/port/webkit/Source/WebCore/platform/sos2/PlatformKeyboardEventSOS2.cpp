#include "config.h"
#include "PlatformKeyboardEvent.h"

namespace WebCore {
OptionSet<PlatformEvent::Modifier> PlatformKeyboardEvent::currentStateOfModifierKeys() {
    return s_currentModifiers.value_or(OptionSet<Modifier>{});
}

void PlatformKeyboardEvent::disambiguateKeyDownEvent(Type type, bool backwardsCompatibility) {
    ASSERT(m_type == Type::KeyDown);
    ASSERT(type == Type::RawKeyDown || type == Type::Char);
    m_type = type;
    if (backwardsCompatibility) return;
    if (type == Type::RawKeyDown) {
        m_text = emptyString();
        m_unmodifiedText = emptyString();
    } else m_keyIdentifier = emptyString();
}
}
