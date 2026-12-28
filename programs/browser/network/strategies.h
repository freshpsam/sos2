#pragma once
#include <wtf/Forward.h>

namespace WebCore {
class ResourceError;
}

namespace SOS2 {
// What WebCore asks its platform for: loaders, media, Blobs and permissions.
void installPlatformStrategies();
// A load of an address WebCore blocks (a port such as SMTP's): WebCore
// cancels it, and the page shows it as a failed load (navigation.cpp).
WebCore::ResourceError blockedError(const WTF::URL &);
bool isBlockedError(const WebCore::ResourceError &);
}
