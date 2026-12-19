#pragma once
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <wtf/MainThread.h>
#include <wtf/WorkQueue.h>

struct sqlite3;

namespace WTF {
template <typename> class UniqueRef;
}

namespace WebCore {
struct ClientOrigin;
class IDBValue;
class StorageProvider;
}

namespace SOS2 {
// The most an SOS2 file holds (user_abi.h).
constexpr uint64_t fileLimit = 32 * 1024 * 1024;

// The browser's files on /data (web_filesystem.cpp): bytes read or written
// whole, or false; a file replaced by one written beside it and renamed over
// it, so that another process reads the old file or the new, whole; and a
// file name for text, 16 hex digits of its SHA-256 hash, which two texts
// share once in 2^64.
bool readAll(int fd, std::span<uint8_t>);
bool writeAll(int fd, std::span<const uint8_t>);
bool replaceFile(const std::string &path, std::span<const uint8_t>);
std::string hashedName(std::string_view);

// The next value a persistent decoder holds, or false.
template <typename Decoder, typename T> bool next(Decoder &decoder, T &value) {
    std::optional<T> item;
    decoder >> item;
    if (item) value = std::move(*item);
    return !!item;
}

// navigator.storage: estimate(), persist() and the origin private file system
// (web_filesystem.cpp), for a page's configuration.
WTF::UniqueRef<WebCore::StorageProvider> createStorageProvider();
// Clear-Site-Data's "storage": the partition's origin private file system.
void clearFileSystem(const WebCore::ClientOrigin &);
// The file system handles an IndexedDB value holds: their entries stay known
// for as long as this process, which its databases do not outlive.
void keepFileHandles(const WebCore::IDBValue &);

// What the stores that keep an origin's files on /data share: the Cache API's
// (web_cachestorage.cpp), the origin private file system's and IndexedDB's
// Blob values (web_indexeddb.cpp).
namespace OriginStorage {
// The thread their work runs on, so that no page thread waits for the disk.
WTF::WorkQueue &queue();
// Runs work on the queue, then done with its result on the main thread.
template <typename Work, typename Done> void run(Work &&work, Done &&done) {
    queue().dispatch([work = std::forward<Work>(work), done = std::forward<Done>(done)]() mutable {
        WTF::callOnMainThread(
            [done = WTF::move(done), result = work()]() mutable { done(WTF::move(result)); });
    });
}
// On the queue: its own connection to the profile's database (web_state),
// null until a page set the database up.
sqlite3 *database();
// The key an origin's storage is kept under: the origin, with the top
// origin first when a page of another site embeds it.
std::string partition(const WebCore::ClientOrigin &);
// This process's directory for files on their way to their place in /data:
// its name and lock come at the first call, which may come from any thread,
// and the directory itself with temporaryDirectory() or whoever first writes
// there. Empty if it cannot be. Another process removes it once this one has
// ended.
std::string temporaryPath();
// temporaryPath(), made.
std::string temporaryDirectory();
// On the queue: whether partition's stores may grow by bytes, within its
// quota and the volume's free space, which then counts them as taken.
bool allow(std::string_view partition, int64_t bytes);
// From any thread: whether a store already holding currentBytes may grow by
// bytes within the per-origin quota and /data's free-space reserve.
bool allowBytes(int64_t currentBytes, int64_t bytes);
// Total bytes of regular files under directory.
int64_t directoryBytes(const std::string &directory);
}
}
