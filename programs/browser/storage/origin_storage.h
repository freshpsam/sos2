#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <wtf/MainThread.h>
#include <wtf/WorkQueue.h>

struct sqlite3;

namespace WebCore {
struct ClientOrigin;
}

// What the stores that keep an origin's files on /data share (origin_storage.cpp):
// the Cache API's (caches.cpp), the origin private file system's
// (filesystem.cpp) and IndexedDB's Blob values (indexeddb.cpp).
namespace SOS2::OriginStorage {
// The thread their work runs on, so that no page thread waits for the disk.
WTF::WorkQueue &queue();
// Runs work on the queue, then done with its result on the main thread.
template <typename Work, typename Done> void run(Work &&work, Done &&done) {
    queue().dispatch([work = std::forward<Work>(work), done = std::forward<Done>(done)]() mutable {
        WTF::callOnMainThread(
            [done = WTF::move(done), result = work()]() mutable { done(WTF::move(result)); });
    });
}
// On the queue: its own connection to the profile's database (state.h),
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
// Its name, which names this process in file_locks (filesystem.cpp); empty
// until it has one.
std::string owner();
// Whether the process whose temporary directory is named owner still runs.
// The kernel lock on the directory ends with its process; a process that
// ended loses its directory and its file locks here.
bool alive(const std::string &owner);
// A partition's quota, or 0 when /data cannot be measured.
int64_t quota();
// On the queue: whether partition's stores may grow by bytes, within its
// quota and the volume's free space, which then counts them as taken.
bool allow(std::string_view partition, int64_t bytes);
// From any thread: whether a store already holding currentBytes may grow by
// bytes within the per-origin quota and /data's free-space reserve.
bool allowBytes(int64_t currentBytes, int64_t bytes);
}
