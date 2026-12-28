#pragma once
#include <wtf/Function.h>

namespace WebCore {
struct ClientOrigin;
struct NotificationData;
class ResourceError;
class ResourceHandle;
class ResourceLoader;
class ResourceRequest;
class SharedBuffer;
class SubresourceLoader;
}

// Service workers in the page's own process (service_workers.cpp).
namespace SOS2 {
void installServiceWorkers();
// Whether a service worker of the page's takes the loader's request, which
// the loader strategy was about to load: if it does not answer, otherwise
// loads it after all.
bool fetchThroughServiceWorker(WebCore::SubresourceLoader &, WTF::Function<void()> &&otherwise);
// The network redirected a navigation's (or worker script's) request, which
// WebCore approved: the new request is matched to a registration again
// (WebKit's shouldTryToMatchRegistrationOnRedirection). If this returns
// true, the load waits: resume goes on with the loader's request if no worker
// answers it; if one does, the load ends with the loader.
bool serviceWorkerMayTakeRedirect(WebCore::ResourceHandle &,
                                  WTF::Function<void(WebCore::ResourceRequest &&)> &&resume);
// The loader ended before its service worker answered.
void cancelServiceWorkerFetch(WebCore::ResourceLoader &);
// The loader no longer defers: what its service worker answered meanwhile
// goes on.
void resumeServiceWorkerFetch(WebCore::ResourceLoader &);
// The loader's response is saved instead of shown (convertToDownload): the
// body of its service worker's answer goes on to read, which returns false
// to end it there, and then its end to ended, a null error if the body is
// whole. False if no service worker answers the loader.
bool takeServiceWorkerFetch(WebCore::ResourceLoader &,
                            WTF::Function<bool(const WebCore::SharedBuffer &)> &&read,
                            WTF::Function<void(const WebCore::ResourceError &)> &&ended);
// Clear-Site-Data's "storage": the partition's registrations.
void clearServiceWorkers(const WebCore::ClientOrigin &);
// A registration's notification (showNotification(), notifications.cpp),
// which its getNotifications() lists, the newest of a tag only, until a
// script closes it, which fires notificationclose in the registration's
// worker, or the registration goes.
void serviceWorkerNotificationShown(WebCore::NotificationData &&);
void serviceWorkerNotificationClosed(const WebCore::NotificationData &);
}
