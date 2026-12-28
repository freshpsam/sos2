#pragma once

#include "ExceptionOr.h"
#include <wtf/Forward.h>

namespace WebCore {

class Navigator;

// Checks the arguments as HTML says and registers nothing: SOS2 has no
// handler for other schemes to give a page.
class NavigatorContentUtils {
public:
    static ExceptionOr<void> registerProtocolHandler(Navigator&, const String& scheme, const String& url);
    static ExceptionOr<void> unregisterProtocolHandler(Navigator& navigator, const String& scheme, const String& url) { return registerProtocolHandler(navigator, scheme, url); }
};

} // namespace WebCore
