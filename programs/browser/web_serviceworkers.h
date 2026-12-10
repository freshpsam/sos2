#pragma once
#include <wtf/Function.h>

namespace WebCore {
struct ClientOrigin;
class ResourceLoader;
class SubresourceLoader;
}

// Service workers in the page's own process (web_serviceworkers.cpp).
namespace SOS2 {
void installServiceWorkers();
// Whether a service worker of the page's takes the loader's request, which
// the loader strategy was about to load: if it does not answer, otherwise
// loads it after all.
bool fetchThroughServiceWorker(WebCore::SubresourceLoader &, WTF::Function<void()> &&otherwise);
// The loader ended before its service worker answered.
void cancelServiceWorkerFetch(WebCore::ResourceLoader &);
// The loader no longer defers: what its service worker answered meanwhile
// goes on.
void resumeServiceWorkerFetch(WebCore::ResourceLoader &);
// Clear-Site-Data's "storage": the partition's registrations.
void clearServiceWorkers(const WebCore::ClientOrigin &);
}
