#pragma once
#include <wtf/Forward.h>
#include <wtf/Function.h>
#include <optional>

namespace WebCore {
class CacheStorageProvider;
class ResourceRequest;
struct ClientOrigin;
struct CrossOriginEmbedderPolicy;
namespace DOMCacheEngine {
struct CrossThreadRecord;
}
}

namespace SOS2 {
// The Cache API's storage (web_cachestorage.cpp): one provider for the page,
// its workers and its service workers.
WebCore::CacheStorageProvider &cacheStorageProvider();
// Clear-Site-Data's "storage": the partition's caches go, as caches.delete()
// removes each.
void clearCacheStorage(const WebCore::ClientOrigin &);
// A service worker's static route to its caches (WebKit's
// NetworkStorageManager::queryCacheStorage): the partition's first record
// that matches the request, of the cache named if a name is given, answered
// on the main thread.
void matchCacheStorage(
    const WebCore::ClientOrigin &, const WebCore::ResourceRequest &, const WTF::String &cacheName,
    const WebCore::CrossOriginEmbedderPolicy &,
    WTF::Function<void(std::optional<WebCore::DOMCacheEngine::CrossThreadRecord> &&)> &&);
}
