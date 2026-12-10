#pragma once
// Web notifications (new Notification(), Notification.requestPermission()
// and .permission, navigator.permissions' "notifications") for a page's
// own scripts and its dedicated workers'. A request asks the person once an
// origin, with the browser's Allow and Block question (web_picker.h); the
// answer is kept in the browser's /data/notifications, a line an origin
// ("allow https://example.com" or "block ..."), which every page's process
// reads at most once a second. Closing the question answers neither: the
// page hears "default" and may ask again.
// A notification shows as the desktop's notice (browserNotice): its title
// and body, in the top bar for a few seconds, a tap on it showing the page.
// It closes after 5 s, as the notice goes, or when the page closes it; it
// is never clicked. A service worker's would show without its events.
#include <wtf/Forward.h>

namespace WebCore {
class Page;
class PermissionController;
}

namespace SOS2 {
// Every page needs it: WebCore's Document::notificationClient() takes it
// as given, Notification.permission included.
void provideNotifications(WebCore::Page &);
// navigator.permissions' answers, for PermissionController::setSharedController
// (web_platform.cpp): notifications' as decided, every other permission
// "prompt", as WPE WebKit answers when its application does not. A decision
// changes the origin's PermissionStatus objects.
Ref<WebCore::PermissionController> permissionController();
}
