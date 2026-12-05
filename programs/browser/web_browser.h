#pragma once
#include <wtf/URL.h>

namespace WebCore {
class Page;
class Document;
class ResourceError;
}

namespace SOS2 {
WTF::URL initialBrowserURL();
void browserCommitted(WebCore::Document &);
void browserFailed(const WTF::URL &);
void handleBrowserCommands(WebCore::Page &);
// The side bar's buttons (web_bar.h). Back loads the address before the one
// shown, when there is one (browserCanGoBack: as publishBrowserState last
// found); Reload loads the one shown again, and the history keeps its place.
bool browserCanGoBack();
void browserBack(WebCore::Page &);
void browserReload(WebCore::Page &);
void publishBrowserState(WebCore::Page &);
// A load of an address WebCore blocks (a port such as SMTP's): WebCore
// cancels it, and the page shows it as a failed load (web_navigation.cpp).
WebCore::ResourceError blockedError(const WTF::URL &);
bool isBlockedError(const WebCore::ResourceError &);
}
