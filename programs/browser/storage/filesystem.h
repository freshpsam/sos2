#pragma once
#include <cstdint>
#include <string_view>

namespace WTF {
template <typename> class UniqueRef;
}

namespace WebCore {
struct ClientOrigin;
class IDBValue;
class StorageProvider;
}

namespace SOS2 {
// navigator.storage: estimate(), persist() and the origin private file system
// (filesystem.cpp), for a page's configuration.
WTF::UniqueRef<WebCore::StorageProvider> createStorageProvider();
// Clear-Site-Data's "storage": the partition's origin private file system.
void clearFileSystem(const WebCore::ClientOrigin &);
// On the storage queue (origin_storage.h): what a partition's file system
// holds, and what its open streams and access handles may add to it.
int64_t fileSystemBytes(std::string_view partition);
// The file system handles an IndexedDB value holds: their entries stay known
// for as long as this process, which its databases do not outlive.
void keepFileHandles(const WebCore::IDBValue &);
}
