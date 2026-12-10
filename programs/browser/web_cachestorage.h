#pragma once

namespace WebCore {
class CacheStorageProvider;
struct ClientOrigin;
}

namespace SOS2 {
// The Cache API's storage (web_cachestorage.cpp): one provider for the page,
// its workers and its service workers.
WebCore::CacheStorageProvider &cacheStorageProvider();
// Clear-Site-Data's "storage": the partition's caches go, as caches.delete()
// removes each.
void clearCacheStorage(const WebCore::ClientOrigin &);
}
