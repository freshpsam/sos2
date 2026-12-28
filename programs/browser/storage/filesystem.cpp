// navigator.storage and the origin private file system. WebCore makes its
// calls on the main thread (a worker's pass through its
// WorkerFileSystemStorageConnection); the work runs on a queue of the page
// process's own (OriginStorage::queue), which the Cache API's storage shares
// (caches.cpp), and results go back to the main thread.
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
// temporary directory; those of a process that ended go (OriginStorage::alive).
// A move or a removal holds its entry, in this process alone, until its page
// hears of it.
//
// SOS2 never evicts what pages store, so persisted() and persist() answer true.
#include "config.h"
#include "filesystem.h"
#include "files.h"
#include "origin_storage.h"
#include "state.h"
#include "storage.h"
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
#include <wtf/Expected.h>
#include <wtf/HashMap.h>
#include <wtf/UUID.h>
#include <wtf/UniqueRef.h>
#include <wtf/WorkQueue.h>
#include <wtf/text/CString.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <functional>
#include <map>
#include <set>
#include <vector>

namespace SOS2 {
using namespace WebCore;

namespace {
using Clock = std::chrono::steady_clock;
constexpr const char *fileRoot = "/data/opfs";

String string(const std::string &value) { return String::fromUTF8(value); }

std::string fileDirectory(std::string_view partition) {
    return std::string(fileRoot) + '/' + hashedName(partition);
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

// Calls a page's callback back with the queue's result, as convert gives it,
// or with the exception for its failure.
template <typename Callback, typename Convert> auto answer(Callback &&callback, Convert convert) {
    return [callback = WTF::move(callback), convert](auto &&result) mutable {
        if (!result) return callback(exception(result.error()));
        callback(convert(WTF::move(*result)));
    };
}

using OriginStorage::alive;
using OriginStorage::owner;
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
        std::string path, partition;
        std::optional<FileSystemHandleIdentifier> handle;
        // Its copy (copyPath) and, while that is open (openCopy), its file: it
        // failed if closing that did.
        unsigned copy;
        int fd = -1;
        bool failed = false;
        uint32_t size = 0, position = 0; // within fileLimit
        uint64_t used = 0;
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
    // The bytes each partition's file system held when it was last walked (stored).
    std::map<std::string, std::pair<int64_t, Clock::time_point>, std::less<>> walked;
    // The entries that moves and removals hold (release).
    std::set<std::string> busy;
    unsigned temporaries = 0;
    // Counts the streams' uses of their copies (openCopy).
    uint64_t uses = 0;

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
                                      "(path=?1 OR (path>=?1||'/' AND path<?1||'0'))",
                                  path, owner());
            while (rows.next()) owners.push_back(rows.text(0));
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
                                      "(exclusive<>?3 OR ?3=1)",
                                  path, self, int64_t(mode));
            while (rows.next()) conflicting.push_back(rows.text(0));
        }
        bool free = true;
        for (auto &other : conflicting) free = free && !alive(other);
        return State::commit(db, free && State::run(db, "INSERT OR REPLACE INTO file_locks "
                                                        "VALUES(?,?,?)",
                                                    path, self, int64_t(mode)));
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
        if (sqlite3 *db = OriginStorage::database(); db && !self.empty())
            State::run(db, "DELETE FROM file_locks WHERE path=? AND owner=?", path, self);
    }

    static std::string copyPath(const Writable &writable) {
        return OriginStorage::temporaryPath() + "/w" + std::to_string(writable.copy);
    }

    // The streams' copies kept open: a process has 64 handles for all it does.
    static constexpr unsigned openCopies = 8;

    // Opens a stream's copy, in place of the one longest unused if so many are.
    bool openCopy(Writable &writable, int flags = 0) {
        writable.used = ++uses;
        if (writable.fd >= 0) return true;
        Writable *oldest = nullptr;
        unsigned open = 0;
        for (auto &value : writables.values()) {
            if (value.fd < 0) continue;
            ++open;
            if (!oldest || value.used < oldest->used) oldest = &value;
        }
        if (open >= openCopies && ::close(std::exchange(oldest->fd, -1))) oldest->failed = true;
        writable.fd = ::open(copyPath(writable).c_str(), O_RDWR | flags, 0600);
        return writable.fd >= 0;
    }

    // A writable that failed or was aborted: its copy goes.
    void discard(Writable &&writable) {
        if (writable.fd >= 0) ::close(writable.fd);
        unlink(copyPath(writable).c_str());
        unlock(writable.path);
    }

    // Ends the access handles and streams that are of something.
    template <typename Of> void end(Of of) {
        accesses.removeIf([&](auto &entry) {
            if (!of(entry.value)) return false;
            changed(entry.value.partition);
            unlock(entry.value.path);
            return true;
        });
        writables.removeIf([&](auto &entry) {
            if (!of(entry.value)) return false;
            discard(WTF::move(entry.value));
            return true;
        });
    }

    std::optional<Failure> command(Writable &writable, FileSystemWriteCommandType type,
                                   std::optional<uint64_t> position, std::optional<uint64_t> size,
                                   std::span<const uint8_t> data) {
        if (writable.failed) return Failure::Unknown;
        switch (type) {
            case FileSystemWriteCommandType::Write: {
                uint64_t at = position.value_or(writable.position);
                if (at > fileLimit || data.size() > fileLimit - at) return Failure::Quota;
                uint64_t end = at + data.size();
                uint64_t growth = end > writable.size ? end - writable.size : 0;
                if (!OriginStorage::allow(writable.partition, int64_t(growth)))
                    return Failure::Quota;
                if (!openCopy(writable) || lseek(writable.fd, off_t(at), SEEK_SET) < 0)
                    return Failure::Unknown;
                if (!writeAll(writable.fd, data))
                    return errno == ENOSPC ? Failure::Quota : Failure::Unknown;
                writable.size += uint32_t(growth);
                writable.position = uint32_t(end);
                return std::nullopt;
            }
            case FileSystemWriteCommandType::Seek:
                if (!position) return Failure::MissingArgument;
                if (*position > fileLimit) return Failure::Unknown;
                writable.position = uint32_t(*position);
                return std::nullopt;
            case FileSystemWriteCommandType::Truncate: {
                if (!size) return Failure::MissingArgument;
                int64_t growth = int64_t(*size) - int64_t(writable.size);
                if (*size > fileLimit || !OriginStorage::allow(writable.partition, growth))
                    return Failure::Quota;
                if (!openCopy(writable) || ftruncate(writable.fd, off_t(*size)))
                    return Failure::Unknown;
                writable.size = uint32_t(*size);
                writable.position = std::min(writable.position, writable.size);
                return std::nullopt;
            }
        }
        return Failure::Unknown;
    }

public:
    // The bytes a partition's file system holds: walked again after a second,
    // once this process changed them, and while a page writes them itself.
    int64_t stored(std::string_view partition) {
        auto now = Clock::now();
        bool writing = false;
        for (auto &access : accesses.values()) writing |= access.partition == partition;
        if (auto at = walked.find(partition);
            !writing && at != walked.end() && now - at->second.second < std::chrono::seconds(1))
            return at->second.first;
        int64_t bytes = treeBytes(fileDirectory(partition));
        walked.insert_or_assign(std::string(partition), std::make_pair(bytes, now));
        return bytes;
    }

    // What its open streams hold in their copies, and what its access handles
    // may still write.
    int64_t pending(std::string_view partition) {
        int64_t bytes = 0;
        for (auto &writable : writables.values())
            if (writable.partition == partition) bytes += writable.size;
        for (auto &access : accesses.values()) {
            if (access.partition != partition) continue;
            struct stat info;
            int64_t size = stat(access.path.c_str(), &info) ? 0 : info.st_size;
            bytes += std::max<int64_t>(0, int64_t(access.capacity) - size);
        }
        return bytes;
    }

    // This process changed its files.
    void changed(std::string_view partition) {
        if (auto at = walked.find(partition); at != walked.end()) walked.erase(at);
    }

    Expected<Opened, Failure> root(const std::string &partition) {
        auto path = fileDirectory(partition);
        if (!makeDirectory(fileRoot) || !makeDirectory(path))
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
        if (kind == Kind::Directory) made = makeDirectory(path);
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
        end([&](auto &value) { return value.handle == identifier; });
        if (entry.global) unreference(*entry.global);
    }

    void clearPartition(const std::string &partition) {
        auto within = [&](auto &value) { return value.partition == partition; };
        end(within);
        handles.removeIf([&](auto &entry) { return within(entry.value); });
        globals.removeIf([&](auto &entry) { return within(entry.value); });
        removeTree(fileDirectory(partition));
        changed(partition);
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
            changed(partition);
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
        if (root && !makeDirectory(entry->path)) return makeUnexpected(Failure::Unknown);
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
                    changed(entry->partition);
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
        return Granted{access, fd, capacity};
    }

    // The access handle closed its file itself.
    void closeAccess(FileSystemSyncAccessHandleIdentifier access) {
        auto value = accesses.take(access);
        if (value.path.empty()) return;
        changed(value.partition);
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
        if (!OriginStorage::allow(value.partition, int64_t(delta))) return std::nullopt;
        return value.capacity = next;
    }

    Expected<FileSystemWritableFileStreamIdentifier, Failure>
    createWritable(FileSystemHandleIdentifier identifier, bool keepExistingData, Mode mode) {
        auto *entry = find(identifier);
        if (!entry) return makeUnexpected(Failure::Unknown);
        if (entry->directory) return makeUnexpected(Failure::TypeMismatch);
        if (OriginStorage::temporaryDirectory().empty()) return makeUnexpected(Failure::Unknown);
        // A file being removed is held, not yet missing.
        if (!lock(entry->path, mode)) return makeUnexpected(Failure::NoModification);
        Writable writable{entry->path, entry->partition, identifier, ++temporaries};
        struct stat info;
        std::optional<Failure> failure;
        if (stat(entry->path.c_str(), &info)) failure = Failure::NotFound;
        else if (!openCopy(writable, O_CREAT | O_TRUNC)) failure = Failure::Unknown;
        else if (keepExistingData && !OriginStorage::allow(entry->partition, info.st_size))
            failure = Failure::Quota;
        else if (keepExistingData) {
            writable.size = uint32_t(info.st_size);
            if (!copyInto(writable.fd, entry->path.c_str(), 0, writable.size))
                failure = errno == ENOSPC ? Failure::Quota : Failure::Unknown;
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
        bool closed = !writable.failed && (writable.fd < 0 || !::close(writable.fd));
        writable.fd = -1;
        if (!closed || rename(copyPath(writable).c_str(), writable.path.c_str())) {
            auto failure = closed && errno == ENOENT ? Failure::NotFound : Failure::Unknown;
            discard(WTF::move(writable));
            return failure;
        }
        changed(writable.partition);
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
    void openHandle(FileSystemHandleIdentifier parent, const String &name, Kind kind, bool create,
                    GetHandleCallback &&callback) {
        run([parent, name = utf8(name), kind,
             create] { return files().open(parent, name, kind, create); },
            answer(WTF::move(callback), [this](Opened &&opened) {
                return FileSystemHandleCloseScope::create(opened.global, opened.identifier,
                                                          opened.kind, *this);
            }));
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
    static ExceptionOr<void> release(std::string &&path) {
        OriginStorage::queue().dispatch([path = WTF::move(path)] { files().release(path); });
        return {};
    }

    void move(FileSystemHandleIdentifier identifier,
              std::optional<FileSystemHandleIdentifier> destination, const String &name,
              VoidCallback &&callback) final {
        run([identifier, destination,
             name = utf8(name)] { return files().move(identifier, destination, name); },
            answer(WTF::move(callback), release));
    }

    void remove(FileSystemHandleIdentifier identifier, bool recursive,
                VoidCallback &&callback) final {
        run([identifier, recursive] { return files().remove(identifier, recursive); },
            answer(WTF::move(callback), release));
    }

    void getUniqueId(FileSystemHandleIdentifier identifier, StringCallback &&callback) final {
        run([identifier] { return files().uniqueId(identifier); },
            answer(WTF::move(callback), string));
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
            answer(WTF::move(callback), [](auto &&components) {
                return components ? std::optional(WTF::map(*components, string)) : std::nullopt;
            }));
    }

    void getFile(FileSystemHandleIdentifier identifier, StringCallback &&callback) final {
        run([identifier] { return files().file(identifier); },
            answer(WTF::move(callback), string));
    }

    void createSyncAccessHandle(FileSystemHandleIdentifier identifier,
                                FileSystemSyncAccessHandleMode mode,
                                GetAccessHandleCallback &&callback) final {
        run([identifier, mode = lockMode(mode)] { return files().createAccess(identifier, mode); },
            answer(WTF::move(callback), [](Granted &&granted) {
                return SyncAccessHandleInfo{granted.identifier,
                                            FileSystem::FileHandle::adopt(granted.fd),
                                            granted.capacity};
            }));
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
            answer(WTF::move(callback), std::identity()));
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
            answer(WTF::move(callback), [](auto &&names) { return WTF::map(names, string); }));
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
            answer(WTF::move(callback), std::identity()));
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
            answer(WTF::move(callback), [](Opened &&opened) {
                return DirectoryInfo{opened.global, opened.identifier, &fileConnection()};
            }));
    }

    // Usage counts this process's IndexedDB databases, the only ones its
    // pages see (indexeddb.cpp).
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
                                          : uint64_t(stored + files().stored(partition) +
                                                     databaseBlobBytes()) +
                                                databases,
                                      uint64_t(OriginStorage::quota()));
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

UniqueRef<StorageProvider> createStorageProvider() { return makeUniqueRef<Provider>(); }

void clearFileSystem(const ClientOrigin &origin) {
    OriginStorage::queue().dispatch([partition = OriginStorage::partition(origin)] {
        files().clearPartition(partition);
    });
}

int64_t fileSystemBytes(std::string_view partition) {
    return files().stored(partition) + files().pending(partition);
}

// Each takes a reference that nothing gives back: WebCore's backing store
// keeps no record of the handles in a value.
void keepFileHandles(const IDBValue &value) {
    if (value.fileSystemHandleGlobalIdentifiers().isEmpty()) return;
    OriginStorage::queue().dispatch([list = value.fileSystemHandleGlobalIdentifiers()] {
        for (auto global : list) files().reference(global);
    });
}
}
