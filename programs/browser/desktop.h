#pragma once
#include <wtf/URL.h>

namespace WebCore {
class Page;
class LocalFrame;
}

namespace SOS2 {
// The address the card opened with, for its first window.
WTF::URL initialBrowserURL(WebCore::Page &);
// A window's main frame committed or finished a load, or failed one: its
// address, and whether it had committed.
void browserCommitted(WebCore::LocalFrame &);
void browserFailed(WebCore::LocalFrame &, const WTF::URL &, bool committed);
// The side bar's buttons (panels/bar.h). Back goes to the session history's
// entry before the page shown, or stops a load under way, or returns to the
// page a new address that failed was to follow (browserCanGoBack: whether it
// has any of these to go to); Reload loads the page shown again in its place.
bool browserCanGoBack(WebCore::Page &);
// A link's or script's new window that has no opener: its address in a new
// page of the desktop's, shown, as a phone's browser opens a tab (http and
// https only; the page must be in view). Whether it opened. One with an
// opener is a popup over it (window.h).
bool browserOpen(const WTF::URL &);
// A line the desktop shows in its top bar for a few seconds, over whichever
// page is in view: a notification's title and body, a finished download. A
// tap on it shows this page. Whether the desktop took it.
bool browserNotice(const WTF::String &);
void browserBack(WebCore::Page &);
void browserReload(WebCore::Page &);
// The window in front's address and title, for the top bar.
void publishBrowserState(WebCore::Page &);
}
