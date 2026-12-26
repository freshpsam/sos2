// The room, the temporary directory and the queue that an origin's stores on
// /data share. Each partition may keep a quarter of /data in its caches and
// files, and no write may leave less than a sixteenth of it free (8 MiB at
// least). A process that ended leaves its temporary directory and its rows in
// file_locks (filesystem.cpp) behind: another one tells by taking the kernel
// lock the owner held while it lived, and removes them.
#include "config.h"
#include "origin_storage.h"
#include "files.h"
#include "filesystem.h"
#include "state.h"
#include "storage.h"
#include <WebCore/ClientOrigin.h>
#include <sos2/system.h>
#include <wtf/NeverDestroyed.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>

namespace SOS2::OriginStorage {
using namespace WebCore;

namespace {
using Clock = std::chrono::steady_clock;
constexpr const char *temporaryRoot = "/data/temporary";

// This process's temporary directory's name, once it has one.
std::mutex ownerMutex;
std::string ownerName;

// What /data has: measured at most every 5 s (statvfs walks all of
// littlefs), with what this process took since counted off.
std::mutex volumeMutex;
struct Volume {
    int64_t total = 0, free = 0;
    Clock::time_point measured;
} volume;

// With volumeMutex held; false if /data could never be measured.
bool measureLocked() {
    auto now = Clock::now();
    if (volume.total && now - volume.measured < std::chrono::seconds(5)) return true;
    struct statvfs info;
    if (statvfs("/data", &info)) return volume.total;
    volume.total = int64_t(info.f_blocks) * int64_t(info.f_frsize);
    volume.free = int64_t(info.f_bavail) * int64_t(info.f_frsize);
    volume.measured = now;
    return volume.total;
}

// Removes what processes that ended left in /data/temporary.
void sweepTemporary() {
    for (auto &name : names(temporaryRoot))
        if (name != owner()) alive(name);
}
} // namespace

WorkQueue &queue() {
    static NeverDestroyed<Ref<WorkQueue>> instance(WorkQueue::create("SOS2 storage"_s));
    return instance.get();
}

sqlite3 *database() {
    static sqlite3 *db;
    static Clock::time_point retry;
    if (!db && Clock::now() >= retry) {
        db = State::connect(profileDatabase);
        retry = Clock::now() + std::chrono::seconds(1);
    }
    return db;
}

std::string partition(const ClientOrigin &origin) {
    auto client = utf8(origin.clientOrigin.toString());
    if (origin.topOrigin == origin.clientOrigin) return client;
    return utf8(origin.topOrigin.toString()) + ' ' + client;
}

std::string temporaryPath() {
    std::lock_guard lock(ownerMutex);
    auto root = std::string(temporaryRoot) + '/';
    if (ownerName.empty()) {
        uint64_t random;
        if (getentropy(&random, sizeof random)) return {};
        // The lock comes first: a directory whose lock another process can take
        // belongs to a process that ended.
        auto name = hex(random);
        if (sos2_path_lock((root + name).c_str(), 1)) return {};
        ownerName = name;
        queue().dispatch(sweepTemporary);
    }
    return root + ownerName;
}

std::string temporaryDirectory() {
    static std::atomic<bool> made;
    auto path = temporaryPath();
    if (path.empty() || made) return path;
    if (!makeDirectory(temporaryRoot) || !makeDirectory(path)) return {};
    made = true;
    return path;
}

std::string owner() {
    std::lock_guard lock(ownerMutex);
    return ownerName;
}

bool alive(const std::string &owner) {
    auto path = std::string(temporaryRoot) + '/' + owner;
    if (sos2_path_lock(path.c_str(), 1)) return true; // held, or no lock to probe with
    removeTree(path);
    if (sqlite3 *db = database())
        State::run(db, "DELETE FROM file_locks WHERE owner=?", owner);
    sos2_path_lock(path.c_str(), 0);
    return false;
}

int64_t quota() {
    std::lock_guard lock(volumeMutex);
    return measureLocked() ? volume.total / 4 : 0;
}

bool allow(std::string_view partition, int64_t bytes) {
    if (bytes <= 0) return true;
    sqlite3 *db = database();
    int64_t caches = db ? State::cacheBytes(db, partition) : 0;
    return caches >= 0 && allowBytes(caches + fileSystemBytes(partition), bytes);
}

bool allowBytes(int64_t currentBytes, int64_t bytes) {
    if (bytes <= 0) return true;
    std::lock_guard lock(volumeMutex);
    if (currentBytes < 0 || !measureLocked() || bytes > volume.total / 4 - currentBytes ||
        volume.free - bytes < std::max<int64_t>(8 << 20, volume.total / 16))
        return false;
    volume.free -= bytes;
    return true;
}
}
