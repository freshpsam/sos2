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
// The side bar's buttons (web_bar.h). Back goes to the session history's
// entry before the page shown, or stops a load under way, or after a failed
// one returns to the page it left (browserCanGoBack: as publishBrowserState
// last found); Reload loads the page shown again in its place.
bool browserCanGoBack();
// A link's or script's new window: its address in a new page of the
// desktop's, shown, as a phone's browser opens a tab (http and https only;
// the page must be in view). Whether it opened.
bool browserOpen(const WTF::URL &);
// A line the desktop shows in its top bar for a few seconds, over whichever
// page is in view: a notification's title and body, a finished download. A
// tap on it shows this page. Whether the desktop took it.
bool browserNotice(const WTF::String &);
void browserBack(WebCore::Page &);
void browserReload(WebCore::Page &);
void publishBrowserState(WebCore::Page &);
// A load of an address WebCore blocks (a port such as SMTP's): WebCore
// cancels it, and the page shows it as a failed load (web_navigation.cpp).
WebCore::ResourceError blockedError(const WTF::URL &);
bool isBlockedError(const WebCore::ResourceError &);
}
