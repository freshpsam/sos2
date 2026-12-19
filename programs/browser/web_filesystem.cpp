// navigator.storage and the origin private file system. WebCore makes its
// calls on the main thread (a worker's pass through its
// WorkerFileSystemStorageConnection); the work runs on a queue of the page
// process's own (OriginStorage::queue), which the Cache API's storage shares
// (web_cachestorage.cpp), and results go back to the main thread.
//
// An origin's file system is a directory, /data/opfs/<hash of its partition>,
// holding its entries as files and directories of the same names, so that
// the origin's pages in other processes find what one stored. A
// FileSystemWritableFileStream writes a copy in the process's temporary
// directory, which replaces the file when the stream closes (rename is atomic
// within /data); a FileSystemSyncAccessHandle writes the file itself. Both
// lock the file in the mode the page asked for, which shares it only with
// locks of the same mode (siloed streams, read-only or readwrite-unsafe
// access handles), or with none: in this process, and for the others in the
// profile database's file_locks table, under the name of this process's
// temporary directory. A process that ended leaves its rows and its
// directory behind: another one tells by taking the kernel lock the owner
// held while it lived (temporaryDirectory), and removes them. A move or a
// removal holds its entry, in this process alone, until its page hears of it.
//
// Each partition may keep a quarter of /data in its caches and files, and no
// write may leave less than a sixteenth of it free (8 MiB at least). SOS2
// never evicts what pages store, so persisted() and persist() answer true.
#define MBEDTLS_CONFIG_FILE <sos2/mbedtls_config.h>
#include "config.h"
#include "web_filesystem.h"
#include "web_state.h"
#include "web_storage.h"
#include <mbedtls/sha256.h>
#include <WebCore/ClientOrigin.h>
#include <WebCore/ExceptionOr.h>
#include <WebCore/FileSystemHandleCloseScope.h>
#include <WebCore/FileSystemStorageConnection.h>
#include <WebCore/FileSystemWriteCloseReason.h>
#include <WebCore/FileSystemWriteCommandType.h>
#include <WebCore/IDBValue.h>
#include <WebCore/StorageConnection.h>
#include <WebCore/StorageEstimate.h>
#include <WebCore/StorageProvider.h>
#include <sos2/system.h>
#include <wtf/CryptographicallyRandomNumber.h>
#include <wtf/Expected.h>
#include <wtf/HashMap.h>
#include <wtf/MainThread.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/UUID.h>
#include <wtf/UniqueRef.h>
#include <wtf/WorkQueue.h>
#include <wtf/text/CString.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <map>
#include <mutex>
#include <set>
#include <vector>

namespace SOS2 {
using namespace WebCore;

namespace {
using Clock = std::chrono::steady_clock;
constexpr const char *temporaryRoot = "/data/temporary";
constexpr const char *fileRoot = "/data/opfs";

String string(const std::string &value) {
    return String::fromUTF8(std::span<const char>(value.data(), value.size()));
}

std::string hex(uint64_t value) {
    char text[17];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(value));
    return text;
}

// The names in a directory, empty when it cannot be read.
std::vector<std::string> names(const std::string &directory) {
    std::vector<std::string> result;
    if (DIR *dir = opendir(directory.c_str())) {
        while (auto *entry = readdir(dir)) {
            std::string_view name = entry->d_name;
            if (name != "." && name != "..") result.emplace_back(name);
        }
        closedir(dir);
    }
    return result;
}

bool removeTree(const std::string &path) {
    struct stat info;
    if (stat(path.c_str(), &info)) return errno == ENOENT;
    if (!S_ISDIR(info.st_mode)) return !unlink(path.c_str()) || errno == ENOENT;
    for (auto &name : names(path)) removeTree(path + '/' + name);
    return !rmdir(path.c_str()) || errno == ENOENT;
}

// The bytes the files under directory hold.
int64_t treeBytes(const std::string &directory) {
    int64_t total = 0;
    std::vector<std::string> pending{directory};
    while (!pending.empty()) {
        auto path = std::move(pending.back());
        pending.pop_back();
        for (auto &name : names(path)) {
            auto child = path + '/' + name;
            struct stat info;
            if (stat(child.c_str(), &info)) continue;
            if (S_ISDIR(info.st_mode)) pending.push_back(std::move(child));
            else total += info.st_size;
        }
    }
    return total;
}

// This process's temporary directory's name, which names it in file_locks;
// empty until it has one.
std::mutex ownerMutex;
std::string ownerName;

std::string owner() {
    std::lock_guard lock(ownerMutex);
    return ownerName;
}

// Whether the process whose temporary directory is named owner still runs.
// The kernel lock on the directory ends with its process; a process that
// ended loses its directory and its file locks here.
bool alive(const std::string &owner) {
    auto path = std::string(temporaryRoot) + '/' + owner;
    if (sos2_path_lock(path.c_str(), 1)) return true; // held, or no lock to probe with
    removeTree(path);
    if (sqlite3 *db = OriginStorage::database()) {
        State::Statement forget(db, "DELETE FROM file_locks WHERE owner=?");
        forget.text(1, owner);
        forget.step();
    }
    sos2_path_lock(path.c_str(), 0);
    return false;
}

// What /data has: measured at most every 5 s (statvfs walks all of
// littlefs), with what this process took since counted off.
std::mutex volumeMutex;
struct Volume {
    int64_t total = 0, free = 0;
    Clock::time_point measured;
} volume;

struct AccessReservation {
    std::string partition, path;
    uint64_t capacity = 0;
};

std::map<std::string, int64_t, std::less<>> pendingPartitionBytes;
std::map<uint64_t, AccessReservation> accessReservations;

void adjustPending(std::string_view partition, int64_t delta) {
    if (!delta) return;
    std::lock_guard lock(volumeMutex);
    auto at = pendingPartitionBytes.find(partition);
    if (at == pendingPartitionBytes.end()) {
        if (delta > 0) pendingPartitionBytes.emplace(std::string(partition), delta);
        return;
    }
    at->second += delta;
    if (at->second <= 0) pendingPartitionBytes.erase(at);
}

void setAccessReservation(uint64_t id, const std::string &partition, const std::string &path,
                          uint64_t capacity) {
    std::lock_guard lock(volumeMutex);
    accessReservations.insert_or_assign(id, AccessReservation{partition, path, capacity});
}

void clearAccessReservation(uint64_t id) {
    std::lock_guard lock(volumeMutex);
    accessReservations.erase(id);
}

bool hasAccessReservation(std::string_view partition) {
    std::lock_guard lock(volumeMutex);
    for (const auto &[_, reservation] : accessReservations)
        if (reservation.partition == partition) return true;
    return false;
}

int64_t pendingBytes(std::string_view partition) {
    int64_t total = 0;
    std::vector<std::pair<std::string, uint64_t>> active;
    {
        std::lock_guard lock(volumeMutex);
        if (auto at = pendingPartitionBytes.find(partition); at != pendingPartitionBytes.end())
            total += at->second;
        for (const auto &[_, reservation] : accessReservations)
            if (reservation.partition == partition)
                active.emplace_back(reservation.path, reservation.capacity);
    }
    for (const auto &[path, cap] : active) {
        struct stat info;
        uint64_t onDisk = !stat(path.c_str(), &info) && info.st_size > 0 ? uint64_t(info.st_size) : 0;
        if (cap > onDisk) total += int64_t(cap - onDisk);
    }
    return total;
}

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

int64_t quota() {
    std::lock_guard lock(volumeMutex);
    return measureLocked() ? volume.total / 4 : 0;
}

// Whether bytes more leave /data its reserve, which they then count against.
bool roomLocked(int64_t bytes) {
    if (bytes <= 0) return true;
    if (!measureLocked() || volume.free - bytes < std::max<int64_t>(8 << 20, volume.total / 16))
        return false;
    volume.free -= bytes;
    return true;
}

bool room(int64_t bytes) {
    std::lock_guard lock(volumeMutex);
    return roomLocked(bytes);
}

std::string fileDirectory(std::string_view partition) {
    return std::string(fileRoot) + '/' + hashedName(partition);
}

// The bytes each partition's file system holds, walked again after a second
// or once this process changed it.
std::map<std::string, std::pair<int64_t, Clock::time_point>, std::less<>> fileBytesSeen;

int64_t fileBytes(std::string_view partition) {
    auto now = Clock::now();
    if (!hasAccessReservation(partition)) {
        auto at = fileBytesSeen.find(partition);
        if (at != fileBytesSeen.end() && now - at->second.second < std::chrono::seconds(1))
            return at->second.first;
    }
    int64_t bytes = treeBytes(fileDirectory(partition));
    fileBytesSeen.insert_or_assign(std::string(partition), std::make_pair(bytes, now));
    return bytes;
}

void filesChanged(std::string_view partition) {
    if (auto at = fileBytesSeen.find(partition); at != fileBytesSeen.end()) fileBytesSeen.erase(at);
}

// Removes what processes that ended left in /data/temporary.
void sweepTemporary(const std::string &own) {
    for (auto &name : names(temporaryRoot))
        if (name != own) alive(name);
}

// Failures, as the queue reports them; the main thread makes WebCore's
// exceptions of them, as WebKit's convertToException does.
enum class Failure : uint8_t {
    Unknown,
    NotFound,
    TypeMismatch,
    InvalidName,
    NoModification,
    InvalidModification,
    InvalidState,
    MissingArgument,
    InvalidData,
    Quota
};

Exception exception(Failure failure) {
    switch (failure) {
        case Failure::NotFound: return Exception{ExceptionCode::NotFoundError};
        case Failure::TypeMismatch:
            return Exception{ExceptionCode::TypeMismatchError,
                             "File type is incompatible with handle type"_s};
        case Failure::InvalidName: return Exception{ExceptionCode::TypeError, "Name is invalid"_s};
        case Failure::NoModification: return Exception{ExceptionCode::NoModificationAllowedError};
        case Failure::InvalidModification:
            return Exception{ExceptionCode::InvalidModificationError};
        case Failure::InvalidState: return Exception{ExceptionCode::InvalidStateError};
        case Failure::MissingArgument:
            return Exception{ExceptionCode::TypeError, "Required argument is missing"_s};
        case Failure::InvalidData:
            return Exception{ExceptionCode::TypeError, "Data type is invalid"_s};
        case Failure::Quota:
            return Exception{ExceptionCode::QuotaExceededError, "Requested space above quota"_s};
        case Failure::Unknown: break;
    }
    return Exception{ExceptionCode::UnknownError};
}

ExceptionOr<void> outcome(std::optional<Failure> failure) {
    if (failure) return exception(*failure);
    return {};
}

using OriginStorage::run;

// https://fs.spec.whatwg.org/#valid-file-name, and no NUL, which no SOS2 path holds.
bool validName(std::string_view name) {
    return !name.empty() && name != "." && name != ".." &&
           name.find_first_of(std::string_view("/\\\0", 3)) == name.npos;
}

enum class Kind : uint8_t { File, Directory, Any };

// What a lock shares its file with: locks of its own mode, but an exclusive
// one with none. file_locks keeps the value in its column "exclusive", where
// 1 is exclusive.
enum class Mode : uint8_t { Siloed, Exclusive, ReadOnly, Unsafe };

Mode lockMode(FileSystemSyncAccessHandleMode mode) {
    switch (mode) {
        case FileSystemSyncAccessHandleMode::ReadOnly: return Mode::ReadOnly;
        case FileSystemSyncAccessHandleMode::ReadwriteUnsafe: return Mode::Unsafe;
        case FileSystemSyncAccessHandleMode::Readwrite: break;
    }
    return Mode::Exclusive;
}

Mode lockMode(FileSystemWritableFileStreamMode mode) {
    return mode == FileSystemWritableFileStreamMode::Exclusive ? Mode::Exclusive : Mode::Siloed;
}

struct Opened {
    FileSystemHandleGlobalIdentifier global;
    FileSystemHandleIdentifier identifier;
    FileSystemHandleKind kind;
};

struct Granted {
    FileSystemSyncAccessHandleIdentifier identifier;
    int fd;
    uint64_t capacity;
};

// The handles pages hold and what they have open, on the queue.
class Files {
    struct Entry {
        std::string path, partition;
        bool directory = false;
        std::optional<FileSystemHandleGlobalIdentifier> global;
    };

    // An entry as a serialized handle names it, while references last.
    struct Global {
        std::string path, partition;
        bool directory = false;
        unsigned references = 0;
    };

    struct Writable {
        std::string path, temporary, partition;
        std::optional<FileSystemHandleIdentifier> handle;
        int fd = -1;
        uint64_t size = 0;
    };

    struct Access {
        std::string path, partition;
        std::optional<FileSystemHandleIdentifier> handle;
        uint64_t capacity = 0;
    };

    struct Lock {
        Mode mode;
        unsigned count;
    };

    HashMap<FileSystemHandleIdentifier, Entry> handles;
    HashMap<FileSystemHandleGlobalIdentifier, Global> globals;
    HashMap<FileSystemWritableFileStreamIdentifier, Writable> writables;
    HashMap<FileSystemSyncAccessHandleIdentifier, Access> accesses;
    std::map<std::string, Lock> locks;
    // The entries that moves and removals hold (release).
    std::set<std::string> busy;
    unsigned temporaries = 0;

    Entry *find(FileSystemHandleIdentifier identifier) {
        auto at = handles.find(identifier);
        return at == handles.end() ? nullptr : &at->value;
    }

    // Its strings are copies: a parent's partition is in handles, whose
    // entries move as it grows.
    Opened add(std::string path, std::string partition, bool directory) {
        auto identifier = FileSystemHandleIdentifier::generate();
        auto global = FileSystemHandleGlobalIdentifier::generate();
        globals.set(global, Global{path, partition, directory, 1});
        handles.set(identifier, Entry{std::move(path), std::move(partition), directory, global});
        return {global, identifier,
                directory ? FileSystemHandleKind::Directory : FileSystemHandleKind::File};
    }

    void unreference(FileSystemHandleGlobalIdentifier global) {
        auto at = globals.find(global);
        if (at != globals.end() && !--at->value.references) globals.remove(at);
    }

    // Whether this process holds a lock on path or below it.
    bool lockedLocal(const std::string &path) {
        auto below = path + '/';
        auto within = [&](const std::string &held) {
            return held == path || held.starts_with(below);
        };
        for (auto &[held, lock] : locks)
            if (within(held)) return true;
        for (auto &held : busy)
            if (within(held)) return true;
        return false;
    }

    // Whether another live process holds a lock on path or below it (caller
    // holds a write transaction on db to prevent TOCTOU races with share()).
    bool lockedShared(sqlite3 *db, const std::string &path) {
        std::vector<std::string> owners;
        {
            State::Statement rows(db, "SELECT DISTINCT owner FROM file_locks WHERE owner<>?2 AND "
                                      "(path=?1 OR (path>=?1||'/' AND path<?1||'0'))");
            rows.text(1, path);
            rows.text(2, owner());
            while (rows.step() == SQLITE_ROW) owners.push_back(rows.text(0));
        }
        for (auto &other : owners)
            if (alive(other)) return true;
        return false;
    }

    template <typename Work>
    std::optional<Failure> withLockCheck(const std::string &path, const std::string *other,
                                         Work &&work) {
        if (lockedLocal(path) || (other && lockedLocal(*other))) return Failure::NoModification;
        sqlite3 *db = OriginStorage::database();
        if (!db) return work();
        if (!State::exec(db, "BEGIN IMMEDIATE")) return Failure::Unknown;
        if (lockedShared(db, path) || (other && lockedShared(db, *other))) {
            State::commit(db, false);
            return Failure::NoModification;
        }
        auto result = work();
        State::commit(db, !result);
        return result;
    }

    // Records a lock on path for other processes to see, unless one of
    // theirs conflicts. Without the database or a temporary directory, locks
    // hold in this process alone.
    bool share(const std::string &path, Mode mode) {
        auto self = OriginStorage::temporaryPath().empty() ? std::string() : owner();
        sqlite3 *db = OriginStorage::database();
        if (self.empty() || !db) return true;
        if (!State::exec(db, "BEGIN IMMEDIATE")) return false;
        std::vector<std::string> conflicting;
        {
            State::Statement rows(db, "SELECT owner FROM file_locks WHERE path=? AND owner<>? AND "
                                      "(exclusive<>?3 OR ?3=1)");
            rows.text(1, path);
            rows.text(2, self);
            rows.number(3, int64_t(mode));
            while (rows.step() == SQLITE_ROW) conflicting.push_back(rows.text(0));
        }
        bool free = true;
        for (auto &other : conflicting) free = free && !alive(other);
        if (free) {
            State::Statement put(db, "INSERT OR REPLACE INTO file_locks VALUES(?,?,?)");
            put.text(1, path);
            put.text(2, self);
            put.number(3, int64_t(mode));
            free = put.step() == SQLITE_DONE;
        }
        return State::commit(db, free);
    }

    bool lock(const std::string &path, Mode mode) {
        if (busy.contains(path)) return false;
        if (auto at = locks.find(path); at != locks.end()) {
            if (mode != at->second.mode || mode == Mode::Exclusive) return false;
            ++at->second.count;
            return true;
        }
        if (!share(path, mode)) return false;
        locks.emplace(path, Lock{mode, 1});
        return true;
    }

    void unlock(const std::string &path) {
        auto at = locks.find(path);
        if (at == locks.end() || --at->second.count) return;
        locks.erase(at);
        auto self = owner();
        if (sqlite3 *db = OriginStorage::database(); db && !self.empty()) {
            State::Statement forget(db, "DELETE FROM file_locks WHERE path=? AND owner=?");
            forget.text(1, path);
            forget.text(2, self);
            forget.step();
        }
    }

    // A writable that failed or was aborted: its copy goes.
    void discard(Writable &&writable) {
        adjustPending(writable.partition, -int64_t(writable.size));
        if (writable.fd >= 0) ::close(writable.fd);
        unlink(writable.temporary.c_str());
        unlock(writable.path);
    }

    std::optional<Failure> command(Writable &writable, FileSystemWriteCommandType type,
                                   std::optional<uint64_t> position, std::optional<uint64_t> size,
                                   std::span<const uint8_t> data) {
        struct stat info;
        off_t current = lseek(writable.fd, 0, SEEK_CUR);
        if (fstat(writable.fd, &info) || current < 0) return Failure::Unknown;
        uint64_t length = info.st_size;
        switch (type) {
            case FileSystemWriteCommandType::Write: {
                uint64_t at = position.value_or(current);
                if (at > fileLimit || data.size() > fileLimit - at) return Failure::Quota;
                uint64_t nextLength = std::max(length, at + data.size());
                if (nextLength > length &&
                    !OriginStorage::allow(writable.partition, int64_t(nextLength - length)))
                    return Failure::Quota;
                if (lseek(writable.fd, off_t(at), SEEK_SET) < 0) return Failure::Unknown;
                if (!writeAll(writable.fd, data))
                    return errno == ENOSPC ? Failure::Quota : Failure::Unknown;
                if (nextLength > writable.size) {
                    adjustPending(writable.partition, int64_t(nextLength - writable.size));
                    writable.size = nextLength;
                }
                return std::nullopt;
            }
            case FileSystemWriteCommandType::Seek:
                if (!position) return Failure::MissingArgument;
                if (*position > fileLimit || lseek(writable.fd, off_t(*position), SEEK_SET) < 0)
                    return Failure::Unknown;
                return std::nullopt;
            case FileSystemWriteCommandType::Truncate:
                if (!size) return Failure::MissingArgument;
                if (*size > fileLimit ||
                    (*size > length &&
                     !OriginStorage::allow(writable.partition, int64_t(*size - length))))
                    return Failure::Quota;
                if (ftruncate(writable.fd, off_t(*size))) return Failure::Unknown;
                if (*size != writable.size) {
                    adjustPending(writable.partition, int64_t(*size) - int64_t(writable.size));
                    writable.size = *size;
                }
                if (uint64_t(current) > *size && lseek(writable.fd, off_t(*size), SEEK_SET) < 0)
                    return Failure::Unknown;
                return std::nullopt;
        }
        return Failure::Unknown;
    }

public:
    Expected<Opened, Failure> root(const std::string &partition) {
        auto path = fileDirectory(partition);
        if ((mkdir(fileRoot, 0700) && errno != EEXIST) ||
            (mkdir(path.c_str(), 0700) && errno != EEXIST))
            return makeUnexpected(Failure::Unknown);
        return add(path, partition, true);
    }

    Expected<Opened, Failure> open(FileSystemHandleIdentifier parent, const std::string &name,
                                   Kind kind, bool create) {
        auto *directory = find(parent);
        if (!directory) return makeUnexpected(Failure::Unknown);
        if (!directory->directory) return makeUnexpected(Failure::TypeMismatch);
        if (!validName(name)) return makeUnexpected(Failure::InvalidName);
        auto path = directory->path + '/' + name;
        // Such a path cannot exist, nor be made.
        if (path.size() > USER_PATH_MAX)
            return makeUnexpected(create ? Failure::InvalidName : Failure::NotFound);
        struct stat info;
        if (!stat(path.c_str(), &info)) {
            bool existing = S_ISDIR(info.st_mode);
            if (kind != Kind::Any && existing != (kind == Kind::Directory))
                return makeUnexpected(Failure::TypeMismatch);
            return add(path, directory->partition, existing);
        }
        if (errno != ENOENT) return makeUnexpected(Failure::Unknown);
        if (!create) return makeUnexpected(Failure::NotFound);
        bool made;
        if (kind == Kind::Directory) made = !mkdir(path.c_str(), 0700) || errno == EEXIST;
        else {
            int fd = ::open(path.c_str(), O_RDWR | O_CREAT, 0600);
            made = fd >= 0 && !::close(fd);
        }
        if (!made) return makeUnexpected(errno == ENOENT ? Failure::NotFound : Failure::Unknown);
        return add(path, directory->partition, kind == Kind::Directory);
    }

    // A handle goes with what it has open.
    void close(FileSystemHandleIdentifier identifier) {
        auto entry = handles.take(identifier);
        if (entry.path.empty()) return;
        Vector<FileSystemSyncAccessHandleIdentifier> open;
        for (auto &[access, value] : accesses)
            if (value.handle == identifier) open.append(access);
        for (auto access : open) closeAccess(access);
        Vector<FileSystemWritableFileStreamIdentifier> streams;
        for (auto &[stream, value] : writables)
            if (value.handle == identifier) streams.append(stream);
        for (auto stream : streams) discard(writables.take(stream));
        if (entry.global) unreference(*entry.global);
    }

    void clearPartition(const std::string &partition) {
        Vector<FileSystemHandleIdentifier> ownedHandles;
        for (auto &[identifier, entry] : handles)
            if (entry.partition == partition) ownedHandles.append(identifier);
        for (auto identifier : ownedHandles) close(identifier);

        Vector<FileSystemSyncAccessHandleIdentifier> ownedAccesses;
        for (auto &[access, value] : accesses)
            if (value.partition == partition) ownedAccesses.append(access);
        for (auto access : ownedAccesses) closeAccess(access);

        Vector<FileSystemWritableFileStreamIdentifier> ownedWritables;
        for (auto &[stream, value] : writables)
            if (value.partition == partition) ownedWritables.append(stream);
        for (auto stream : ownedWritables) discard(writables.take(stream));

        Vector<FileSystemHandleGlobalIdentifier> ownedGlobals;
        for (auto &[global, entry] : globals)
            if (entry.partition == partition) ownedGlobals.append(global);
        for (auto global : ownedGlobals) globals.remove(global);
    }

    bool same(FileSystemHandleIdentifier a, FileSystemHandleIdentifier b) {
        auto *first = find(a), *second = find(b);
        return first && second && first->path == second->path;
    }

    std::optional<Failure> erase(const std::string &path, std::string_view partition,
                                 bool recursive) {
        if (path.size() > USER_PATH_MAX) return Failure::NotFound;
        return withLockCheck(path, nullptr, [&]() -> std::optional<Failure> {
            struct stat info;
            if (stat(path.c_str(), &info)) return Failure::NotFound;
            filesChanged(partition);
            if (!S_ISDIR(info.st_mode))
                return unlink(path.c_str()) ? Failure::Unknown : std::optional<Failure>();
            if (recursive) return removeTree(path) ? std::optional<Failure>() : Failure::Unknown;
            if (!rmdir(path.c_str())) return std::nullopt;
            return names(path).empty() ? Failure::Unknown : Failure::InvalidModification;
        });
    }

    std::optional<Failure> remove(FileSystemHandleIdentifier parent, const std::string &name,
                                  bool recursive) {
        auto *directory = find(parent);
        if (!directory) return Failure::Unknown;
        if (!directory->directory) return Failure::TypeMismatch;
        if (!validName(name)) return Failure::InvalidName;
        return erase(directory->path + '/' + name, directory->partition, recursive);
    }

    // The handle's own entry, which stays held (release); the root of a file
    // system goes with all it holds, and comes back empty.
    Expected<std::string, Failure> remove(FileSystemHandleIdentifier identifier, bool recursive) {
        auto *entry = find(identifier);
        if (!entry) return makeUnexpected(Failure::Unknown);
        bool root = entry->path == fileDirectory(entry->partition);
        if (auto failure = erase(entry->path, entry->partition, recursive || root))
            return makeUnexpected(*failure);
        if (root && mkdir(entry->path.c_str(), 0700) && errno != EEXIST)
            return makeUnexpected(Failure::Unknown);
        busy.insert(entry->path);
        return entry->path;
    }

    void release(const std::string &path) { busy.erase(path); }

    // A name-based UUID of the entry's kind and path, the same for every
    // handle to it, in any process.
    Expected<std::string, Failure> uniqueId(FileSystemHandleIdentifier identifier) {
        auto *entry = find(identifier);
        if (!entry) return makeUnexpected(Failure::Unknown);
        auto name = (entry->directory ? "d" : "f") + entry->path;
        // RFC 4122's namespace for URLs: any fixed one serves.
        WTF::UUID space{0x6ba7b8119dad11d1, 0x80b400c04fd430c8};
        return utf8(WTF::UUID::createVersion5(space, asBytes(std::span(name))).toString());
    }

    Expected<std::optional<std::vector<std::string>>, Failure>
    resolve(FileSystemHandleIdentifier base, FileSystemHandleIdentifier possibleDescendant) {
        auto *ancestor = find(base), *entry = find(possibleDescendant);
        if (!ancestor || !entry) return makeUnexpected(Failure::Unknown);
        std::optional<std::vector<std::string>> components;
        auto below = ancestor->path + '/';
        if (entry->path != ancestor->path && !entry->path.starts_with(below)) return components;
        components.emplace();
        if (entry->path == ancestor->path) return components;
        for (size_t at = below.size(), end; at <= entry->path.size(); at = end + 1) {
            end = std::min(entry->path.find('/', at), entry->path.size());
            components->push_back(entry->path.substr(at, end - at));
        }
        return components;
    }

    Expected<std::string, Failure> file(FileSystemHandleIdentifier identifier) {
        auto *entry = find(identifier);
        if (!entry) return makeUnexpected(Failure::Unknown);
        if (entry->directory) return makeUnexpected(Failure::TypeMismatch);
        struct stat info;
        if (stat(entry->path.c_str(), &info)) return makeUnexpected(Failure::NotFound);
        return entry->path;
    }

    // Into destination, or within the entry's own directory; the entry then
    // stays held (release).
    Expected<std::string, Failure> move(FileSystemHandleIdentifier identifier,
                                        std::optional<FileSystemHandleIdentifier> destination,
                                        const std::string &name) {
        auto *entry = find(identifier), *directory = destination ? find(*destination) : nullptr;
        if (!entry || (destination && !directory)) return makeUnexpected(Failure::Unknown);
        if (directory && !directory->directory) return makeUnexpected(Failure::TypeMismatch);
        if (directory && directory->partition != entry->partition)
            return makeUnexpected(Failure::InvalidModification);
        if (!validName(name)) return makeUnexpected(Failure::InvalidName);
        // The root has no directory of its own to rename it in.
        if (!directory && entry->path == fileDirectory(entry->partition))
            return makeUnexpected(Failure::InvalidModification);
        auto path = (directory ? directory->path : entry->path.substr(0, entry->path.rfind('/'))) +
                    '/' + name;
        if (path.size() > USER_PATH_MAX) return makeUnexpected(Failure::InvalidName);
        if (path.starts_with(entry->path + '/'))
            return makeUnexpected(Failure::InvalidModification);
        if (auto failure = withLockCheck(entry->path, &path, [&]() -> std::optional<Failure> {
                if (path != entry->path) {
                    if (rename(entry->path.c_str(), path.c_str()))
                        return errno == ENOENT ? Failure::NotFound : Failure::Unknown;
                    filesChanged(entry->partition);
                    entry->path = path;
                    if (auto at = globals.find(*entry->global); at != globals.end())
                        at->value.path = path;
                }
                return std::nullopt;
            }))
            return makeUnexpected(*failure);
        busy.insert(path);
        return path;
    }

    Expected<std::vector<std::string>, Failure> entries(FileSystemHandleIdentifier identifier) {
        auto *entry = find(identifier);
        if (!entry) return makeUnexpected(Failure::Unknown);
        if (!entry->directory) return makeUnexpected(Failure::TypeMismatch);
        struct stat info;
        if (stat(entry->path.c_str(), &info)) return makeUnexpected(Failure::NotFound);
        return names(entry->path);
    }

    Expected<Granted, Failure> createAccess(FileSystemHandleIdentifier identifier, Mode mode) {
        auto *entry = find(identifier);
        if (!entry) return makeUnexpected(Failure::Unknown);
        if (entry->directory) return makeUnexpected(Failure::TypeMismatch);
        if (!lock(entry->path, mode)) return makeUnexpected(Failure::NoModification);
        int fd = ::open(entry->path.c_str(), mode == Mode::ReadOnly ? O_RDONLY : O_RDWR);
        struct stat info;
        if (fd < 0 || fstat(fd, &info)) {
            auto failure = errno == ENOENT ? Failure::NotFound : Failure::Unknown;
            if (fd >= 0) ::close(fd);
            unlock(entry->path);
            return makeUnexpected(failure);
        }
        auto access = FileSystemSyncAccessHandleIdentifier::generate();
        uint64_t capacity = info.st_size;
        accesses.set(access, Access{entry->path, entry->partition, identifier, capacity});
        setAccessReservation(access.toUInt64(), entry->partition, entry->path, capacity);
        return Granted{access, fd, capacity};
    }

    // The access handle closed its file itself.
    void closeAccess(FileSystemSyncAccessHandleIdentifier access) {
        auto value = accesses.take(access);
        if (value.path.empty()) return;
        clearAccessReservation(access.toUInt64());
        filesChanged(value.partition);
        unlock(value.path);
    }

    // Capacity grows as WebKit's FileSystemStorageHandle grows it, up to the
    // most a file holds.
    std::optional<uint64_t> capacity(FileSystemSyncAccessHandleIdentifier access,
                                     uint64_t requested) {
        auto at = accesses.find(access);
        if (at == accesses.end() || requested > fileLimit) return std::nullopt;
        auto &value = at->value;
        if (requested <= value.capacity) return value.capacity;
        uint64_t next = 1024 * 1024;
        while (next < requested) next *= 2;
        next = std::min(next, fileLimit);
        uint64_t delta = next - value.capacity;
        filesChanged(value.partition);
        if (!OriginStorage::allow(value.partition, int64_t(delta))) return std::nullopt;
        setAccessReservation(access.toUInt64(), value.partition, value.path, next);
        return value.capacity = next;
    }

    Expected<FileSystemWritableFileStreamIdentifier, Failure>
    createWritable(FileSystemHandleIdentifier identifier, bool keepExistingData, Mode mode) {
        auto *entry = find(identifier);
        if (!entry) return makeUnexpected(Failure::Unknown);
        if (entry->directory) return makeUnexpected(Failure::TypeMismatch);
        auto directory = OriginStorage::temporaryDirectory();
        if (directory.empty()) return makeUnexpected(Failure::Unknown);
        // A file being removed is held, not yet missing.
        if (!lock(entry->path, mode)) return makeUnexpected(Failure::NoModification);
        Writable writable{entry->path, directory + "/w" + std::to_string(++temporaries),
                          entry->partition, identifier};
        struct stat info;
        std::optional<Failure> failure;
        if (stat(entry->path.c_str(), &info)) failure = Failure::NotFound;
        else if ((writable.fd = ::open(writable.temporary.c_str(), O_RDWR | O_CREAT | O_TRUNC,
                                       0600)) < 0)
            failure = Failure::Unknown;
        else if (keepExistingData && !OriginStorage::allow(entry->partition, info.st_size))
            failure = Failure::Quota;
        else if (keepExistingData) {
            writable.size = uint64_t(info.st_size);
            adjustPending(writable.partition, info.st_size);
            int source = ::open(entry->path.c_str(), O_RDONLY);
            std::vector<uint8_t> buffer(65536);
            ssize_t n = source < 0 ? -1 : 0;
            while (source >= 0 && (n = ::read(source, buffer.data(), buffer.size())) > 0)
                if (!writeAll(writable.fd, std::span(buffer).first(size_t(n)))) n = -1;
            if (source >= 0) ::close(source);
            if (n < 0 || lseek(writable.fd, 0, SEEK_SET)) failure = Failure::Unknown;
        }
        if (failure) {
            discard(WTF::move(writable));
            return makeUnexpected(*failure);
        }
        auto stream = FileSystemWritableFileStreamIdentifier::generate();
        writables.set(stream, WTF::move(writable));
        return stream;
    }

    std::optional<Failure> closeWritable(FileSystemWritableFileStreamIdentifier stream,
                                         FileSystemWriteCloseReason reason) {
        auto at = writables.find(stream);
        if (at == writables.end()) return Failure::InvalidState;
        auto writable = WTF::move(at->value);
        writables.remove(at);
        if (reason == FileSystemWriteCloseReason::Aborted) {
            discard(WTF::move(writable));
            return std::nullopt;
        }
        bool closed = !::close(writable.fd);
        writable.fd = -1;
        if (!closed || rename(writable.temporary.c_str(), writable.path.c_str())) {
            auto failure = closed && errno == ENOENT ? Failure::NotFound : Failure::Unknown;
            discard(WTF::move(writable));
            return failure;
        }
        adjustPending(writable.partition, -int64_t(writable.size));
        filesChanged(writable.partition);
        unlock(writable.path);
        return std::nullopt;
    }

    // As WebKit, a command that fails ends its stream.
    std::optional<Failure> write(FileSystemWritableFileStreamIdentifier stream,
                                 FileSystemWriteCommandType type, std::optional<uint64_t> position,
                                 std::optional<uint64_t> size, const Vector<uint8_t> &data,
                                 bool dataError) {
        auto at = writables.find(stream);
        if (at == writables.end()) return Failure::InvalidState;
        auto failure = dataError ? Failure::InvalidData
                                 : command(at->value, type, position, size, data.span());
        if (failure) discard(writables.take(stream));
        return failure;
    }

    void reference(FileSystemHandleGlobalIdentifier global) {
        if (auto at = globals.find(global); at != globals.end()) ++at->value.references;
    }

    void unreferenceAll(const Vector<FileSystemHandleGlobalIdentifier> &list) {
        for (auto global : list) unreference(global);
    }

    Expected<FileSystemHandleIdentifier, Failure>
    resolveGlobal(const std::string &partition, FileSystemHandleGlobalIdentifier global) {
        auto at = globals.find(global);
        if (at == globals.end() || at->value.partition != partition)
            return makeUnexpected(Failure::InvalidState);
        auto identifier = FileSystemHandleIdentifier::generate();
        handles.set(identifier, Entry{at->value.path, partition, at->value.directory, global});
        ++at->value.references;
        return identifier;
    }
};

Files &files() {
    static Files &instance = *new Files;
    return instance;
}

class FileConnection final : public FileSystemStorageConnection {
    void reply(GetHandleCallback &&callback, Expected<Opened, Failure> &&result) {
        if (!result) return callback(exception(result.error()));
        callback(FileSystemHandleCloseScope::create(result->global, result->identifier,
                                                    result->kind, *this));
    }

    void openHandle(FileSystemHandleIdentifier parent, const String &name, Kind kind, bool create,
                    GetHandleCallback &&callback) {
        run([parent, name = utf8(name), kind,
             create] { return files().open(parent, name, kind, create); },
            [this, callback = WTF::move(callback)](auto &&result) mutable {
                reply(WTF::move(callback), WTF::move(result));
            });
    }

    void closeHandle(FileSystemHandleIdentifier identifier) final {
        OriginStorage::queue().dispatch([identifier] { files().close(identifier); });
    }

    void isSameEntry(FileSystemHandleIdentifier a, FileSystemHandleIdentifier b,
                     SameEntryCallback &&callback) final {
        run([a, b] { return files().same(a, b); },
            [callback = WTF::move(callback)](bool same) mutable { callback(same); });
    }

    // A moved or removed entry stays held until here, as the operation
    // lasts for its page until it hears of it.
    static void finish(VoidCallback &&callback, Expected<std::string, Failure> &&held) {
        if (!held) return callback(exception(held.error()));
        OriginStorage::queue().dispatch([path = WTF::move(*held)] { files().release(path); });
        callback(ExceptionOr<void>());
    }

    void move(FileSystemHandleIdentifier identifier,
              std::optional<FileSystemHandleIdentifier> destination, const String &name,
              VoidCallback &&callback) final {
        run([identifier, destination,
             name = utf8(name)] { return files().move(identifier, destination, name); },
            [callback = WTF::move(callback)](auto &&held) mutable {
                finish(WTF::move(callback), WTF::move(held));
            });
    }

    void remove(FileSystemHandleIdentifier identifier, bool recursive,
                VoidCallback &&callback) final {
        run([identifier, recursive] { return files().remove(identifier, recursive); },
            [callback = WTF::move(callback)](auto &&held) mutable {
                finish(WTF::move(callback), WTF::move(held));
            });
    }

    void getUniqueId(FileSystemHandleIdentifier identifier, StringCallback &&callback) final {
        run([identifier] { return files().uniqueId(identifier); },
            [callback = WTF::move(callback)](auto &&result) mutable {
                if (!result) return callback(exception(result.error()));
                callback(string(*result));
            });
    }

    void getFileHandle(FileSystemHandleIdentifier parent, const String &name, bool create,
                       GetHandleCallback &&callback) final {
        openHandle(parent, name, Kind::File, create, WTF::move(callback));
    }

    void getDirectoryHandle(FileSystemHandleIdentifier parent, const String &name, bool create,
                            GetHandleCallback &&callback) final {
        openHandle(parent, name, Kind::Directory, create, WTF::move(callback));
    }

    void getHandle(FileSystemHandleIdentifier parent, const String &name,
                   GetHandleCallback &&callback) final {
        openHandle(parent, name, Kind::Any, false, WTF::move(callback));
    }

    void removeEntry(FileSystemHandleIdentifier parent, const String &name, bool recursive,
                     VoidCallback &&callback) final {
        run([parent, name = utf8(name),
             recursive] { return files().remove(parent, name, recursive); },
            [callback = WTF::move(callback)](auto failure) mutable { callback(outcome(failure)); });
    }

    void resolve(FileSystemHandleIdentifier base, FileSystemHandleIdentifier descendant,
                 ResolveCallback &&callback) final {
        run([base, descendant] { return files().resolve(base, descendant); },
            [callback = WTF::move(callback)](auto &&result) mutable {
                if (!result) return callback(exception(result.error()));
                if (!*result) return callback(std::optional<Vector<String>>());
                callback(std::optional<Vector<String>>(
                    WTF::map(**result, [](auto &component) { return string(component); })));
            });
    }

    void getFile(FileSystemHandleIdentifier identifier, StringCallback &&callback) final {
        run([identifier] { return files().file(identifier); },
            [callback = WTF::move(callback)](auto &&result) mutable {
                if (!result) return callback(exception(result.error()));
                callback(string(*result));
            });
    }

    void createSyncAccessHandle(FileSystemHandleIdentifier identifier,
                                FileSystemSyncAccessHandleMode mode,
                                GetAccessHandleCallback &&callback) final {
        run([identifier, mode = lockMode(mode)] { return files().createAccess(identifier, mode); },
            [callback = WTF::move(callback)](auto &&result) mutable {
                if (!result) return callback(exception(result.error()));
                callback(SyncAccessHandleInfo{result->identifier,
                                              FileSystem::FileHandle::adopt(result->fd),
                                              result->capacity});
            });
    }

    void closeSyncAccessHandle(FileSystemHandleIdentifier,
                               FileSystemSyncAccessHandleIdentifier access,
                               EmptyCallback &&callback) final {
        run(
            [access] {
                files().closeAccess(access);
                return true;
            },
            [callback = WTF::move(callback)](bool) mutable { callback(); });
    }

    void requestNewCapacityForSyncAccessHandle(FileSystemHandleIdentifier,
                                               FileSystemSyncAccessHandleIdentifier access,
                                               uint64_t capacity,
                                               RequestCapacityCallback &&callback) final {
        run([access, capacity] { return files().capacity(access, capacity); },
            [callback = WTF::move(callback)](auto granted) mutable {
                callback(WTF::move(granted));
            });
    }

    // Access handles are never taken back from their pages.
    void registerSyncAccessHandle(FileSystemSyncAccessHandleIdentifier,
                                  ScriptExecutionContextIdentifier) final { }

    void unregisterSyncAccessHandle(FileSystemSyncAccessHandleIdentifier) final { }

    void invalidateAccessHandle(FileSystemSyncAccessHandleIdentifier) final { }

    void createWritable(ScriptExecutionContextIdentifier, FileSystemHandleIdentifier identifier,
                        bool keepExistingData, FileSystemWritableFileStreamMode mode,
                        StreamCallback &&callback) final {
        run([identifier, keepExistingData, mode = lockMode(mode)] {
                return files().createWritable(identifier, keepExistingData, mode);
            },
            [callback = WTF::move(callback)](auto &&result) mutable {
                if (!result) return callback(exception(result.error()));
                callback(WTF::move(*result));
            });
    }

    void closeWritable(FileSystemHandleIdentifier, FileSystemWritableFileStreamIdentifier stream,
                       FileSystemWriteCloseReason reason, VoidCallback &&callback) final {
        run([stream, reason] { return files().closeWritable(stream, reason); },
            [callback = WTF::move(callback)](auto failure) mutable { callback(outcome(failure)); });
    }

    void executeCommandForWritable(FileSystemHandleIdentifier,
                                   FileSystemWritableFileStreamIdentifier stream,
                                   FileSystemWriteCommandType type,
                                   std::optional<uint64_t> position, std::optional<uint64_t> size,
                                   std::span<const uint8_t> data, bool dataError,
                                   VoidCallback &&callback) final {
        run([stream, type, position, size, data = Vector<uint8_t>(data),
             dataError] { return files().write(stream, type, position, size, data, dataError); },
            [callback = WTF::move(callback)](auto failure) mutable { callback(outcome(failure)); });
    }

    void getHandleNames(FileSystemHandleIdentifier identifier,
                        GetHandleNamesCallback &&callback) final {
        run([identifier] { return files().entries(identifier); },
            [callback = WTF::move(callback)](auto &&result) mutable {
                if (!result) return callback(exception(result.error()));
                callback(WTF::map(*result, [](auto &name) { return string(name); }));
            });
    }

    void addGlobalIdentifierReference(ClientOrigin &&,
                                      FileSystemHandleGlobalIdentifier global) final {
        OriginStorage::queue().dispatch([global] { files().reference(global); });
    }

    void removeGlobalIdentifierReferences(ClientOrigin &&,
                                          Vector<FileSystemHandleGlobalIdentifier> &&list) final {
        OriginStorage::queue().dispatch([list = WTF::move(list)] { files().unreferenceAll(list); });
    }

    void resolveGlobalIdentifier(ClientOrigin &&origin, FileSystemHandleGlobalIdentifier global,
                                 ResolveGlobalIdentifierCallback &&callback) final {
        run([partition = OriginStorage::partition(origin),
             global] { return files().resolveGlobal(partition, global); },
            [callback = WTF::move(callback)](auto &&result) mutable {
                if (!result) return callback(exception(result.error()));
                callback(WTF::move(*result));
            });
    }
};

FileConnection &fileConnection() {
    static FileConnection &instance = adoptRef(*new FileConnection).leakRef();
    return instance;
}

class Connection final : public StorageConnection {
    void getPersisted(ClientOrigin &&, PersistCallback &&callback) final { callback(true); }

    void persist(const ClientOrigin &, PersistCallback &&callback) final { callback(true); }

    // Every handle comes from here: the queue will find the database that
    // file locks are kept in.
    void fileSystemGetDirectory(ClientOrigin &&origin, GetDirectoryCallback &&callback) final {
        openProfile();
        run([partition = OriginStorage::partition(origin)] { return files().root(partition); },
            [callback = WTF::move(callback)](auto &&result) mutable {
                if (!result) return callback(exception(result.error()));
                callback(DirectoryInfo{result->global, result->identifier, &fileConnection()});
            });
    }

    // Usage counts this process's IndexedDB databases, the only ones its
    // pages see (web_indexeddb.cpp).
    void getEstimate(ClientOrigin &&origin, GetEstimateCallback &&callback) final {
        openProfile();
        run(
            [partition = OriginStorage::partition(origin),
             local = localStorageOrigin(origin.clientOrigin), databases = indexedDBBytes(origin)] {
                int64_t stored = 0;
                if (sqlite3 *db = OriginStorage::database())
                    stored = State::storedBytes(db, local, partition);
                return std::make_pair(stored < 0
                                          ? std::optional<uint64_t>()
                                          : uint64_t(stored + fileBytes(partition)) + databases,
                                      uint64_t(quota()));
            },
            [callback = WTF::move(callback)](auto result) mutable {
                if (!result.first || !result.second)
                    return callback(Exception{ExceptionCode::UnknownError});
                callback(StorageEstimate{*result.first, result.second});
            });
    }

    RefPtr<FileSystemStorageConnection> fileSystemStorageConnection() final {
        return &fileConnection();
    }
};

class Provider final : public StorageProvider {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(Provider);

    StorageConnection &storageConnection() final {
        static Connection &instance = adoptRef(*new Connection).leakRef();
        return instance;
    }

    String ensureMediaKeysStorageDirectoryForOrigin(const SecurityOriginData &) final {
        return emptyString();
    }

    void setMediaKeysStorageDirectory(const String &) final { }
};
} // namespace

bool readAll(int fd, std::span<uint8_t> data) {
    while (!data.empty()) {
        ssize_t n = ::read(fd, data.data(), data.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        data = data.subspan(size_t(n));
    }
    return true;
}

bool writeAll(int fd, std::span<const uint8_t> data) {
    while (!data.empty()) {
        ssize_t n = ::write(fd, data.data(), data.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        data = data.subspan(size_t(n));
    }
    return true;
}

bool replaceFile(const std::string &path, std::span<const uint8_t> data) {
    auto part = path + '.' + hex(cryptographicallyRandomNumber<uint64_t>());
    int fd = ::open(part.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return false;
    bool written = writeAll(fd, data);
    if (!::close(fd) && written && !::rename(part.c_str(), path.c_str())) return true;
    ::unlink(part.c_str());
    return false;
}

std::string hashedName(std::string_view text) {
    unsigned char digest[32];
    mbedtls_sha256(reinterpret_cast<const unsigned char *>(text.data()), text.size(), digest, 0);
    static constexpr char digits[] = "0123456789abcdef";
    // 16 digits, which leave a name in the files a store keeps room within
    // USER_PATH_MAX (127 bytes): service workers nest two of them.
    std::string out(16, '0');
    for (size_t i = 0; i < 8; ++i) {
        out[i * 2] = digits[digest[i] >> 4];
        out[i * 2 + 1] = digits[digest[i] & 0xf];
    }
    return out;
}

UniqueRef<StorageProvider> createStorageProvider() { return makeUniqueRef<Provider>(); }

void clearFileSystem(const ClientOrigin &origin) {
    OriginStorage::queue().dispatch([partition = OriginStorage::partition(origin)] {
        files().clearPartition(partition);
        removeTree(fileDirectory(partition));
        filesChanged(partition);
    });
}

// Each takes a reference that nothing gives back: WebCore's backing store
// keeps no record of the handles in a value.
void keepFileHandles(const IDBValue &value) {
    if (value.fileSystemHandleGlobalIdentifiers().isEmpty()) return;
    OriginStorage::queue().dispatch([list = value.fileSystemHandleGlobalIdentifiers()] {
        for (auto global : list) files().reference(global);
    });
}

namespace OriginStorage {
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
    static std::mutex mutex;
    static std::string path;
    std::lock_guard lock(mutex);
    if (!path.empty()) return path;
    uint64_t random;
    if (getentropy(&random, sizeof random)) return {};
    auto name = hex(random), named = std::string(temporaryRoot) + '/' + name;
    // The lock comes first: a directory whose lock another process can take
    // belongs to a process that ended.
    if (sos2_path_lock(named.c_str(), 1)) return {};
    {
        std::lock_guard owned(ownerMutex);
        ownerName = name;
    }
    queue().dispatch([name] { sweepTemporary(name); });
    return path = named;
}

std::string temporaryDirectory() {
    static std::mutex mutex;
    static bool made;
    auto path = temporaryPath();
    std::lock_guard lock(mutex);
    if (path.empty() || made) return path;
    if ((mkdir(temporaryRoot, 0700) && errno != EEXIST) ||
        (mkdir(path.c_str(), 0700) && errno != EEXIST))
        return {};
    made = true;
    return path;
}

bool allow(std::string_view partition, int64_t bytes) {
    if (bytes <= 0) return true;
    sqlite3 *db = database();
    int64_t caches = db ? State::cacheBytes(db, partition) : 0;
    return caches >= 0 && caches + fileBytes(partition) + pendingBytes(partition) + bytes <= quota() &&
           room(bytes);
}

bool allowBytes(int64_t currentBytes, int64_t bytes) {
    if (bytes <= 0) return true;
    std::lock_guard lock(volumeMutex);
    int64_t limit = measureLocked() ? volume.total / 4 : 0;
    return currentBytes >= 0 && bytes <= limit - currentBytes && roomLocked(bytes);
}

int64_t directoryBytes(const std::string &directory) { return treeBytes(directory); }
}
}
