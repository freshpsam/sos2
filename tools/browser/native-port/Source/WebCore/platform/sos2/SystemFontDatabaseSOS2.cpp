#include "config.h"
#include "SystemFontDatabase.h"

namespace WebCore {
auto SystemFontDatabase::platformSystemFontShorthandInfo(FontShorthand) -> SystemFontShorthandInfo {
    return {"DejaVu Sans"_s, 16, normalWeightValue()};
}

void SystemFontDatabase::platformInvalidate() { }
}
