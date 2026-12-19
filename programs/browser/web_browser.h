#pragma once
#include <wtf/URL.h>

namespace WebCore {
class Page;
class LocalFrame;
class ResourceError;
}

namespace SOS2 {
// The address the card opened with, for its first window.
WTF::URL initialBrowserURL(WebCore::Page &);
// A window's main frame finished loading, or failed to (its address).
void browserCommitted(WebCore::LocalFrame &);
void browserFailed(WebCore::LocalFrame &, const WTF::URL &);
// The desktop's commands, for the window in front.
void handleBrowserCommands(WebCore::Page &);
// The side bar's buttons (web_bar.h). Back goes to the session history's
// entry before the page shown, or stops a load under way, or after a failed
// one returns to the page it left (browserCanGoBack: as publishBrowserState
// last found); Reload loads the page shown again in its place.
bool browserCanGoBack();
// A link's or script's new window that has no opener: its address in a new
// page of the desktop's, shown, as a phone's browser opens a tab (http and
// https only; the page must be in view). Whether it opened. One with an
// opener is a popup over it (web_main.cpp).
bool browserOpen(const WTF::URL &);
// Whether pages behave as in WebKit's test runners (web_main.cpp): every new
// window is a popup of the card's, which the runner closes, one without an
// opener too.
bool isTestRunner();
// A line the desktop shows in its top bar for a few seconds, over whichever
// page is in view: a notification's title and body, a finished download. A
// tap on it shows this page. Whether the desktop took it.
bool browserNotice(const WTF::String &);
void browserBack(WebCore::Page &);
void browserReload(WebCore::Page &);
// The window in front's address and title, for the top bar.
void publishBrowserState(WebCore::Page &);
// A load of an address WebCore blocks (a port such as SMTP's): WebCore
// cancels it, and the page shows it as a failed load (web_navigation.cpp).
WebCore::ResourceError blockedError(const WTF::URL &);
bool isBlockedError(const WebCore::ResourceError &);
}
