#include "state.h"
#include <sos2/system.h>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <optional>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace SOS2::State {
namespace {
bool originValid(std::string_view origin) {
    return origin.size() <= 512 &&
           (origin.starts_with("https://") || origin.starts_with("http://")) &&
           origin.find('\0') == origin.npos;
}

// The stamp openSchema puts on the database with its tables: PRAGMA
// application_id ("SOS2") and user_version, raised with every change of them.
constexpr std::pair<int64_t, int64_t> ourStamp{0x534f5332, 2};

// The database's stamp, both 0 before it has one; nothing if it does not
// read.
std::optional<std::pair<int64_t, int64_t>> readStamp(sqlite3 *db) {
    Statement application(db, "PRAGMA application_id"), version(db, "PRAGMA user_version");
    if (!application.next() || !version.next()) return std::nullopt;
    return std::pair(application.number(0), version.number(0));
}

// A connection to the database at path, with what every one sets, or null.
sqlite3 *openDatabase(const std::string &path, int flags = 0) {
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READWRITE | flags, nullptr) == SQLITE_OK) {
        sqlite3_busy_timeout(db, 5000);
        sqlite3_limit(db, SQLITE_LIMIT_LENGTH, 2 * originQuota + 4096);
        sqlite3_db_config(db, SQLITE_DBCONFIG_DEFENSIVE, 1, nullptr);
        if (exec(db, "PRAGMA trusted_schema=OFF;PRAGMA temp_store=MEMORY;")) return db;
    }
    sqlite3_close(db);
    return nullptr;
}
}

// Every page shares the browser profile's database, and the VFS has the pages
// take turns (sdk/sqlite/vfs.c). A writer gives what it changed a new
// version ("" for cookies, else the origin), so other pages reload only that.
// Session cookies are shared too, tagged with this boot's session, which the
// first page after boot names in the profile's /session: every boot empties it.
// The database pages use lives in /session, in RAM. On the eMMC, littlefs copies
// a file's whole tail for each write inside it, and sites that store as they
// load (YouTube) spent half their load in SQLite's writes. The first page
// after boot copies the durable database's bytes from /data. A copy goes back
// 3 s after the last change, or 30 s after the first unsaved one, by one page
// at a time: the one that changed it, or any open page once SQLite's change
// counter in the working copy's header differs from the one the last copy
// recorded. A thread of the page's own makes it (saveDurable): it reads the
// working copy's bytes under a read lock, RAM to RAM, so that a commit waits
// at most that long, then, with no lock held, while the page goes on, writes
// what changed. The durable copy is the database in 32 KiB pieces, kept in a
// directory as packs, a file for each save holding the pieces it wrote, and
// a manifest naming each piece's pack: a save writes only the pieces whose
// bytes changed, to a new pack, then renames a new manifest over the old one
// and removes the packs it no longer names (writeDurable). The database holds
// what sites keep: Wikipedia's 2 MB module cache was written again for each
// of YouTube's few-byte changes, five seconds of the Nexus 5's eMMC every
// half minute. A power loss or restart loses at most those last seconds,
// unless the page that made a change closed before saving it and no page
// stayed open.
struct Store::Impl {
    enum class Status { Retry, Ready, Broken };
    using Clock = std::chrono::steady_clock;
    using Versions = std::map<std::string, int64_t, std::less<>>;
    std::string path, durable;
    sqlite3 *db = nullptr;
    Status status = Status::Retry;
    bool checked = false, unsaved = false;
    Clock::time_point attempted, refreshed, firstUnsaved, lastChange, retryAt, looked;
    std::chrono::seconds retryDelay{3};
    std::string session;
    std::vector<Cookie> jar;
    int64_t sequence = 0;
    int64_t dataVersion = 0;
    Versions versions;
    // The saving thread, started at the first save, and what it shares with
    // the main thread under saveMutex: a request, then its outcome.
    enum class Saved { Idle, Pending, Done, Busy, Failed };
    std::thread saver;
    std::mutex saveMutex;
    std::condition_variable saveWake;
    bool saverStop = false;
    Saved saveState = Saved::Idle;
    Clock::time_point saveStarted;

    Impl(std::string file, std::string copy) : path(std::move(file)), durable(std::move(copy)) {
        open();
    }

    ~Impl() {
        if (saver.joinable()) {
            {
                std::lock_guard lock(saveMutex);
                saverStop = true;
            }
            saveWake.notify_one();
            saver.join();
        }
        sqlite3_close(db);
    }

    static int64_t lookup(const Versions &map, std::string_view scope) {
        auto at = map.find(scope);
        return at == map.end() ? 0 : at->second;
    }

    bool exec(const char *sql) { return State::exec(db, sql); }

    bool commit(bool good) { return State::commit(db, good); }

    // Another page holding the database past the busy timeout is temporary.
    bool busy() const {
        int code = sqlite3_extended_errcode(db);
        return (code & 0xff) == SQLITE_BUSY || (code & 0xff) == SQLITE_LOCKED ||
               code == SQLITE_IOERR_LOCK;
    }

    Status failed() const { return busy() ? Status::Retry : Status::Broken; }

    void changed() {
        lastChange = Clock::now();
        if (!unsaved) firstUnsaved = lastChange;
        unsaved = true;
    }

    // SQLite's file change counter in the working copy's header (bytes
    // 24-27), which every commit raises; 0 when it cannot be read. Read
    // without the database's lock, so that it never waits for a saving page.
    uint32_t changes() const { return __builtin_bswap32(word(path, 24)); }

    // The change counter the last durable copy had, beside the working copy.
    uint32_t saved() const { return word(path + ".saved", 0); }

    void recordSaved(uint32_t value) const {
        writeFile(path + ".saved", {{reinterpret_cast<const char *>(&value), sizeof value}});
    }

    // The word at offset in file, or 0.
    static uint32_t word(const std::string &file, uint32_t offset) {
        uint32_t value = 0;
        int fd = ::open(file.c_str(), O_RDONLY);
        if (fd < 0) return 0;
        if (!readAt(fd, reinterpret_cast<char *>(&value), sizeof value, offset)) value = 0;
        ::close(fd);
        return value;
    }

    // A whole file's bytes, less than 8 MiB (the database stays under 6 MiB).
    static bool readFile(const std::string &file, std::vector<char> &bytes) {
        int fd = ::open(file.c_str(), O_RDONLY);
        if (fd < 0) return false;
        struct stat info;
        bool good = !::fstat(fd, &info) && info.st_size < 8 * 1024 * 1024;
        if (good) {
            bytes.resize(size_t(info.st_size));
            good = readAt(fd, bytes.data(), bytes.size(), 0);
        }
        ::close(fd);
        return good;
    }

    using Span = std::pair<const char *, size_t>;

    // The file written front to back from spans, then synced and closed. 16 KiB at a
    // time: the kernel's file service runs one call at a time for every page,
    // and on the eMMC a piece takes ~10 ms, as long as anyone's next call
    // waits behind it.
    static bool writeAndClose(int fd, const std::vector<Span> &spans) {
        if (fd < 0) return false;
        bool good = true;
        for (auto [data, size] : spans)
            for (size_t at = 0; good && at < size;) {
                ssize_t n = ::write(fd, data + at, std::min<size_t>(size - at, 16384));
                good = n > 0;
                if (good) at += size_t(n);
            }
        good = good && ::fsync(fd) == 0;
        return ::close(fd) == 0 && good;
    }

    static bool writeFile(const std::string &target, const std::vector<Span> &spans) {
        return writeAndClose(::open(target.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600), spans);
    }

    // size bytes at offset in fd.
    static bool readAt(int fd, char *data, size_t size, uint32_t offset) {
        return ::pread(fd, data, size, off_t(offset)) == ssize_t(size);
    }

    // The durable copy (see above): a manifest, which only a rename replaces,
    // and the packs it names, one for each save, holding the pieces that save
    // wrote, each pack's file named for its save and never rewritten.
    static constexpr size_t pieceSize = 32 * 1024;
    static constexpr size_t packsKept = 4;
    static constexpr uint32_t manifestMagic = 0x50534f53; // "SOSP"
    static constexpr uint32_t pendingMagic = 0x4a534f53; // "SOSJ"

    // The manifest's file, little-endian as every target: the head, the
    // pieces, then the hash of both.
    struct Head {
        uint32_t magic, counter, generation; // the copy's change counter; the last save's
    };

    struct Piece {
        uint32_t pack, size; // the save that wrote it
        uint64_t offset, hash; // where in its pack
    };

    struct Manifest {
        Head head{};
        std::vector<Piece> pieces;
    };

    // FNV-1a: a changed piece keeps its old hash by chance once in 2^64.
    static uint64_t hash(const char *data, size_t size) {
        uint64_t value = 0xcbf29ce484222325;
        for (size_t i = 0; i < size; ++i) value = (value ^ uint8_t(data[i])) * 0x100000001b3;
        return value;
    }

    std::string manifestPath() const { return durable + "/manifest"; }

    std::string packPath(uint32_t pack) const { return durable + "/" + std::to_string(pack); }

    // Only a pending save's may have no pieces.
    std::optional<Manifest> readManifest(const std::string &file,
                                         uint32_t magic = manifestMagic) const {
        std::vector<char> bytes;
        Manifest manifest;
        uint64_t sum;
        constexpr size_t least = sizeof(Head) + sizeof sum;
        if (!readFile(file, bytes) || bytes.size() < least ||
            (bytes.size() - least) % sizeof(Piece))
            return std::nullopt;
        size_t end = bytes.size() - sizeof sum, count = (bytes.size() - least) / sizeof(Piece);
        memcpy(&manifest.head, bytes.data(), sizeof(Head));
        memcpy(&sum, bytes.data() + end, sizeof sum);
        if (manifest.head.magic != magic || sum != hash(bytes.data(), end) ||
            count > 8 * 1024 * 1024 / pieceSize || (!count && magic == manifestMagic))
            return std::nullopt;
        manifest.pieces.resize(count);
        if (count)
            memcpy(manifest.pieces.data(), bytes.data() + sizeof(Head), count * sizeof(Piece));
        for (auto &piece : manifest.pieces)
            if (!piece.size || piece.size > pieceSize ||
                (&piece != &manifest.pieces.back() && piece.size != pieceSize) ||
                piece.offset > 8 * 1024 * 1024 - piece.size)
                return std::nullopt;
        return manifest;
    }

    bool writeManifest(const Manifest &manifest, const std::string &file) const {
        std::vector<char> bytes;
        auto put = [&](const void *data, size_t size) {
            auto *from = static_cast<const char *>(data);
            bytes.insert(bytes.end(), from, from + size);
        };
        put(&manifest.head, sizeof(Head));
        put(manifest.pieces.data(), manifest.pieces.size() * sizeof(Piece));
        uint64_t sum = hash(bytes.data(), bytes.size());
        put(&sum, sizeof sum);
        // An unrelated file can already be called manifest.part.
        std::string part = durable + "/.sos2-XXXXXX";
        int fd = ::mkstemp(part.data());
        if (fd < 0) return false;
        if (writeAndClose(fd, {{bytes.data(), bytes.size()}}) &&
            !::rename(part.c_str(), file.c_str()))
            return true;
        ::unlink(part.c_str());
        return false;
    }

    // A pending save records its new pack number and the packs the previous
    // manifest owned. Whichever manifest survived the rename determines
    // which of those files can now be removed, even after a power loss.
    bool finishSave(const Manifest &pending, const Manifest &committed) const {
        std::vector<uint32_t> packs{pending.head.generation};
        for (auto &piece : pending.pieces)
            if (std::find(packs.begin(), packs.end(), piece.pack) == packs.end())
                packs.push_back(piece.pack);
        for (auto pack : packs) {
            if (std::any_of(committed.pieces.begin(), committed.pieces.end(),
                            [pack](const Piece &piece) { return piece.pack == pack; })) continue;
            if (::unlink(packPath(pack).c_str()) && errno != ENOENT) return false;
        }
        return ::unlink((durable + "/manifest.pending").c_str()) == 0;
    }

    // The working copy's bytes as the durable copy: the pieces that changed
    // go to a new pack, then a manifest naming it replaces the old one. A
    // save that would leave more than packsKept packs in use writes every
    // piece to its pack instead. Retired packs go after the manifest commits.
    // littlefs commits to the directory for
    // each file made, synced or removed, and on the Nexus 5 such a commit
    // took 100 ms among a hundred files: a file for each piece made saving
    // 1.5 MB take 10 s, most of it in commits.
    bool writeDurable(const std::vector<char> &bytes, uint32_t counter) const {
        if (::mkdir(durable.c_str(), 0700) && errno != EEXIST) return false;
        Manifest old;
        if (!::access(manifestPath().c_str(), F_OK)) {
            auto manifest = readManifest(manifestPath());
            if (!manifest) return false;
            old = std::move(*manifest);
        } else if (errno != ENOENT) return false;
        std::string journal = durable + "/manifest.pending";
        if (!::access(journal.c_str(), F_OK)) {
            auto pending = readManifest(journal, pendingMagic);
            if (!pending || !finishSave(*pending, old)) return false;
        } else if (errno != ENOENT) return false;

        uint32_t generation = old.head.generation;
        do {
            ++generation;
            if (generation == old.head.generation) return false;
        } while (!::access(packPath(generation).c_str(), F_OK));
        if (errno != ENOENT) return false;
        Manifest next{{manifestMagic, counter, generation}, {}};
        std::vector<uint32_t> packs;
        for (size_t index = 0, at = 0; at < bytes.size(); ++index, at += pieceSize) {
            Piece piece{generation, uint32_t(std::min(pieceSize, bytes.size() - at)), 0, 0};
            piece.hash = hash(bytes.data() + at, piece.size);
            if (index < old.pieces.size() && old.pieces[index].size == piece.size &&
                old.pieces[index].hash == piece.hash)
                piece = old.pieces[index];
            if (std::find(packs.begin(), packs.end(), piece.pack) == packs.end())
                packs.push_back(piece.pack);
            next.pieces.push_back(piece);
        }
        bool whole = packs.size() > packsKept;
        std::vector<Span> written;
        uint32_t offset = 0;
        for (size_t index = 0; index < next.pieces.size(); ++index) {
            auto &piece = next.pieces[index];
            if (!whole && piece.pack != generation) continue;
            piece.pack = generation;
            piece.offset = offset;
            offset += piece.size;
            written.emplace_back(bytes.data() + index * pieceSize, piece.size);
        }
        // Reserve the new number before recording ownership. A file that
        // Shell creates meanwhile must never become a cleanup candidate.
        auto name = packPath(generation);
        int fd = ::open(name.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd < 0) return false;
        Manifest pending = old;
        pending.head.magic = pendingMagic;
        pending.head.generation = generation;
        if (!writeManifest(pending, journal)) {
            ::close(fd);
            ::unlink(name.c_str());
            return false;
        }
        if (!writeAndClose(fd, written)) return false;
        if (!writeManifest(next, manifestPath())) return false;
        return finishSave(pending, next);
    }

    // The durable copy's pieces joined into part, then renamed into place.
    // Pieces whose bytes no longer match the manifest fail the copy.
    Status restore(const std::string &part) {
        std::vector<char> bytes;
        auto manifest = readManifest(manifestPath());
        bool good = manifest.has_value();
        std::map<uint32_t, int> packs;
        for (size_t index = 0; good && index < manifest->pieces.size(); ++index) {
            auto &piece = manifest->pieces[index];
            auto [pack, added] = packs.try_emplace(piece.pack, -1);
            if (added) pack->second = ::open(packPath(piece.pack).c_str(), O_RDONLY);
            size_t at = bytes.size();
            bytes.resize(at + piece.size);
            good = pack->second >= 0 &&
                   readAt(pack->second, bytes.data() + at, piece.size, piece.offset) &&
                   hash(bytes.data() + at, piece.size) == piece.hash;
        }
        for (auto &[pack, fd] : packs)
            if (fd >= 0) ::close(fd);
        if (!good || !writeFile(part, {{bytes.data(), bytes.size()}})) {
            ::unlink(part.c_str());
            return Status::Broken;
        }
        return ::rename(part.c_str(), path.c_str()) ? Status::Retry : Status::Ready;
    }

    // The first page after boot copies the durable database into /session under
    // a lock that ends with its process. A page that finds the copy already
    // there saves it soon if it holds changes the durable copy lacks.
    Status seed() {
        if (!::access(path.c_str(), F_OK)) {
            if (changes() != saved()) changed();
            return Status::Ready;
        }
        bool absent = errno == ENOENT;
        std::string lock = path + ".seed", part = path + ".part";
        if (!absent || sos2_path_lock(lock.c_str(), 1)) return Status::Retry;
        // Another page may have seeded meanwhile. Only a durable database
        // that is surely absent starts an empty one: an empty copy saved back
        // would replace it.
        Status result = Status::Ready;
        if (::access(path.c_str(), F_OK)) {
            if (errno != ENOENT) result = Status::Retry;
            else if (!::access(manifestPath().c_str(), F_OK)) {
                result = restore(part);
                if (result == Status::Ready) recordSaved(changes());
            } else if (errno != ENOENT) result = Status::Retry;
        }
        sos2_path_lock(lock.c_str(), 0);
        return result;
    }

    // Brings the durable copy up to date through the saving thread, when due.
    void save() {
        if (status != Status::Ready) return;
        auto now = Clock::now();
        if (saverBusy(now) || now < retryAt) return;
        if (!unsaved) {
            // Changes another page made and closed without saving.
            if (now - looked < std::chrono::seconds(2)) return;
            looked = now;
            if (uint32_t current = changes(); current && current != saved()) changed();
            return;
        }
        if (now - lastChange < std::chrono::seconds(3) &&
            now - firstUnsaved < std::chrono::seconds(30))
            return;
        if (!saver.joinable()) saver = std::thread([this] { saveLoop(); });
        {
            std::lock_guard lock(saveMutex);
            saveState = Saved::Pending;
        }
        saveStarted = now;
        saveWake.notify_one();
    }

    // Whether a save is still running; a finished one's outcome is taken.
    // Changes committed after it started may be missing from its copy, so
    // they stay unsaved, due 30 s from its start at the latest. Failures
    // retry later and later, up to a minute apart.
    bool saverBusy(Clock::time_point now) {
        Saved result;
        {
            std::lock_guard lock(saveMutex);
            if (saveState == Saved::Pending) return true;
            result = std::exchange(saveState, Saved::Idle);
        }
        if (result == Saved::Idle) return false;
        if (result == Saved::Done) {
            if (lastChange > saveStarted) firstUnsaved = saveStarted;
            else unsaved = false;
            retryDelay = std::chrono::seconds(3);
        } else if (result == Saved::Busy) {
            retryAt = now + std::chrono::seconds(1); // another page is saving
        } else {
            retryAt = now + retryDelay;
            retryDelay = std::min(retryDelay * 2, std::chrono::seconds(60));
        }
        return false;
    }

    // The saving thread: one save per request, on a connection of its own.
    void saveLoop() {
        sqlite3 *reader = nullptr;
        std::unique_lock lock(saveMutex);
        for (;;) {
            saveWake.wait(lock, [&] { return saveState == Saved::Pending || saverStop; });
            if (saverStop) break;
            lock.unlock();
            Saved result = saveDurable(reader);
            lock.lock();
            saveState = result;
        }
        lock.unlock();
        sqlite3_close(reader);
    }

    // One save: the working copy's bytes, read inside a read transaction so
    // that no commit changes them meanwhile, then, with no lock held, written
    // as the durable copy (writeDurable), under a lock that ends with its
    // process, so that two pages never write one copy. A copy whose change
    // counter the last one recorded is not written again.
    Saved saveDurable(sqlite3 *&reader) {
        if (!reader) reader = openDatabase(path);
        if (!reader) return Saved::Failed;
        std::string lock = durable + ".save";
        if (sos2_path_lock(lock.c_str(), 1)) return Saved::Busy;
        std::vector<char> bytes;
        uint32_t counter = 0;
        bool good = State::exec(reader, "BEGIN");
        if (good) {
            {
                Statement read(reader, "SELECT count(*) FROM sqlite_master");
                good = read.next() && readFile(path, bytes) && bytes.size() >= 100;
                counter = changes();
            }
            State::exec(reader, "COMMIT");
        }
        if (good && (!counter || counter != saved())) {
            good = writeDurable(bytes, counter);
            if (good) recordSaved(counter);
        }
        sos2_path_lock(lock.c_str(), 0);
        return good ? Saved::Done : Saved::Failed;
    }

    void open() {
        attempted = Clock::now();
        if (!db) {
            if (auto seeded = seed(); seeded != Status::Ready) {
                status = seeded;
                return;
            }
            db = openDatabase(path, SQLITE_OPEN_CREATE);
            if (!db) {
                status = Status::Broken;
                return;
            }
        }
        status = initialize();
        // Load everything: dataVersion 0 never matches.
        if (status == Status::Ready && !read() && status == Status::Ready) status = Status::Retry;
    }

    // Check and create under the same write lock: another page can have
    // initialized the database while this one waited for it.
    bool openSchema() {
        auto stamp = readStamp(db);
        if (stamp == ourStamp) return true;
        if (stamp != std::pair<int64_t, int64_t>()) return false;
        {
            Statement tables(db, "SELECT count(*) FROM sqlite_master");
            if (!tables.next() || tables.number(0)) return false;
        }
        if (!exec("CREATE TABLE local_items(origin TEXT NOT NULL,key BLOB NOT NULL,"
                  "value BLOB NOT NULL,ordinal INTEGER NOT NULL,PRIMARY KEY(origin,key));"
                  "CREATE TABLE cookies(name TEXT NOT NULL,value TEXT NOT NULL,"
                  "domain TEXT NOT NULL,path TEXT NOT NULL,host_only INTEGER NOT NULL,"
                  "secure INTEGER NOT NULL,http_only INTEGER NOT NULL,same_site INTEGER NOT NULL,"
                  "expires INTEGER NOT NULL,created INTEGER NOT NULL,session TEXT NOT NULL,"
                  "PRIMARY KEY(name,domain,path));"
                  "CREATE TABLE versions(version INTEGER PRIMARY KEY AUTOINCREMENT,"
                  "scope TEXT NOT NULL UNIQUE);"
                  // The Cache API's caches and their records (caches.cpp).
                  // A deleted cache loses its name; its records go once the
                  // process that deleted it no longer uses it, or at the next
                  // boot. A record is found by its URL without the query (key),
                  // then by its URL and what the Vary header of its response
                  // makes it depend on (vary). Its request, response and body
                  // are in /data/caches/<id>, so the database holds only that.
                  "CREATE TABLE caches(id INTEGER PRIMARY KEY AUTOINCREMENT,"
                  "partition TEXT NOT NULL,name BLOB,UNIQUE(partition,name));"
                  "CREATE TABLE cache_records(id INTEGER PRIMARY KEY AUTOINCREMENT,"
                  "cache INTEGER NOT NULL,key TEXT NOT NULL,url TEXT NOT NULL,vary BLOB,"
                  "size INTEGER NOT NULL);"
                  "CREATE INDEX cache_records_key ON cache_records(cache,key);"
                  // The locks pages hold on files of the origin private file
                  // system (filesystem.cpp), each owner named by its
                  // process's temporary directory.
                  "CREATE TABLE file_locks(path TEXT NOT NULL,owner TEXT NOT NULL,"
                  "exclusive INTEGER NOT NULL,PRIMARY KEY(path,owner));"))
            return false;
        return exec(("PRAGMA application_id=" + std::to_string(ourStamp.first) +
                     ";PRAGMA user_version=" + std::to_string(ourStamp.second))
                        .c_str());
    }

    Status initialize() {
        if (!checked) {
            Statement check(db, "PRAGMA quick_check");
            if (!check.next()) return failed();
            if (check.text(0) != "ok") return Status::Broken;
            checked = true;
        }
        // A rollback journal still keeps a page that stops mid-write from
        // breaking the database; syncs would only cost turns in RAM. 6 MiB
        // leaves /session room for the copies littlefs makes while rewriting it.
        // The cache holds all of it: Store::set's quota sums read every item,
        // and through SQLite's default cache, 500 pages, they read an origin
        // past 1 MB from /session on every write (34 ms a write at 800 items).
        if (!exec("PRAGMA journal_mode=DELETE;PRAGMA synchronous=OFF;PRAGMA max_page_count=1536;"
                  "PRAGMA cache_size=1536;") ||
            !exec("BEGIN IMMEDIATE"))
            return failed();
        // An origin without items needs no version: a page that saw one
        // reloads, and AUTOINCREMENT never hands that version out again.
        if (!openSchema() ||
            !exec("DELETE FROM versions WHERE scope<>'' AND scope NOT IN "
                  "(SELECT origin FROM local_items);")) {
            auto result = failed();
            exec("ROLLBACK");
            return result;
        }
        if (!joinSession()) {
            exec("ROLLBACK");
            return Status::Retry;
        }
        if (!commit(true)) return failed();
        return Status::Ready;
    }

    // Inside the write transaction, so exactly one page starts the session.
    bool joinSession() {
        static constexpr const char *file = "/session/id";
        char id[33] = {};
        int fd = ::open(file, O_RDONLY);
        if (fd >= 0) {
            bool valid = ::read(fd, id, 32) == 32 && std::strspn(id, "0123456789abcdef") == 32;
            ::close(fd);
            if (valid) {
                session = id;
                return true;
            }
            ::unlink(file); // Left by a page that stopped while starting a session.
        } else if (errno != ENOENT) return false;
        unsigned char bytes[16];
        if (getentropy(bytes, sizeof(bytes))) return false;
        for (unsigned i = 0; i < sizeof(bytes); ++i) std::snprintf(id + 2 * i, 3, "%02x", bytes[i]);
        fd = ::open(file, O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd < 0) return false;
        bool written = ::write(fd, id, 32) == 32;
        // No page of an earlier boot is left: its file locks go, and so do
        // the caches deleted while it used them (the first change to the
        // caches removes their files, caches.cpp).
        if (::close(fd) || !written ||
            !exec("DELETE FROM cookies WHERE expires=0;DELETE FROM file_locks;"
                  "DELETE FROM cache_records WHERE cache IN "
                  "(SELECT id FROM caches WHERE name IS NULL);"
                  "DELETE FROM caches WHERE name IS NULL;"
                  "INSERT OR REPLACE INTO versions(scope) VALUES('');")) {
            ::unlink(file);
            return false;
        }
        session = id;
        return true;
    }

    bool available() {
        if (status == Status::Retry && Clock::now() - attempted >= std::chrono::seconds(1)) open();
        return status == Status::Ready;
    }

    bool loadCookies() {
        Statement cookies(db,
                          "SELECT name,value,domain,path,host_only,secure,http_only,same_site,"
                          "expires,created FROM cookies WHERE expires<>0 OR session=?",
                          session);
        std::vector<Cookie> loaded;
        int64_t latest = 0;
        size_t bytes = 0;
        while (cookies.next()) {
            Cookie c;
            c.name = cookies.text(0);
            c.value = cookies.text(1);
            c.domain = cookies.text(2);
            c.path = cookies.text(3);
            c.hostOnly = cookies.number(4);
            c.secure = cookies.number(5);
            c.httpOnly = cookies.number(6);
            auto mode = cookies.number(7);
            c.sameSite = SameSite(mode);
            c.expires = cookies.number(8);
            c.created = cookies.number(9);
            if (mode < 0 || mode > 2 || !c.valid()) return false;
            bytes += c.size();
            if (loaded.size() >= 1024 || bytes > 2 * 1024 * 1024) return false;
            latest = std::max(latest, c.created);
            loaded.push_back(std::move(c));
        }
        if (!cookies.done()) return false;
        jar = std::move(loaded);
        sequence = std::max(sequence, latest);
        return true;
    }

    // PRAGMA data_version changes when another connection, here another page,
    // commits; 0 if it cannot be read.
    int64_t currentVersion() {
        Statement version(db, "PRAGMA data_version");
        return version.next() ? version.number(0) : 0;
    }

    // Catches up with what other pages committed. A busy database leaves
    // everything as it was, for the next call; invalid cookies break the store.
    bool catchUp() {
        auto current = currentVersion();
        if (!current) return false;
        if (current == dataVersion) return true;
        Versions next;
        {
            Statement rows(db, "SELECT scope,version FROM versions");
            while (rows.next()) next.emplace(rows.text(0), rows.number(1));
            if (!rows.done()) return false;
        }
        if (lookup(next, "") != lookup(versions, "") && !loadCookies()) {
            if (!busy()) status = Status::Broken;
            return false;
        }
        versions = std::move(next);
        dataVersion = current;
        return true;
    }

    // One read transaction takes the lock once and sees one state.
    bool read() { return exec("BEGIN") && commit(catchUp()); }

    // Reads look at most every 250 ms, so loops over cookies or keys stay cheap.
    void refresh(bool force) {
        if (!available()) return;
        auto now = Clock::now();
        if (!force && now - refreshed < std::chrono::milliseconds(250)) return;
        refreshed = now;
        read();
    }

    // Runs change in one write transaction and gives scope a new version.
    // This page's version follows only if it was current.
    template <class Change> bool transact(std::string_view scope, Change &&change) {
        if (!available() || !exec("BEGIN IMMEDIATE")) return false;
        int64_t previous = 0, next = 0;
        bool good = change();
        if (good) {
            Statement old(db, "SELECT version FROM versions WHERE scope=?", scope);
            bool found = old.next();
            if (found) previous = old.number(0);
            good = (found || old.done()) &&
                   run(db, "INSERT OR REPLACE INTO versions(scope) VALUES(?)", scope);
            next = sqlite3_last_insert_rowid(db);
        }
        if (!commit(good)) return false;
        changed();
        if (lookup(versions, scope) == previous)
            versions.insert_or_assign(std::string(scope), next);
        return true;
    }

    bool erase(const Cookie &c) {
        return run(db, "DELETE FROM cookies WHERE name=? AND domain=? AND path=?", c.name, c.domain,
                   c.path);
    }

    bool put(const Cookie &c) {
        return run(db, "INSERT OR REPLACE INTO cookies VALUES(?,?,?,?,?,?,?,?,?,?,?)", c.name,
                   c.value, c.domain, c.path, c.hostOnly, c.secure, c.httpOnly, int(c.sameSite),
                   c.expires, c.created, c.expires ? std::string_view() : session);
    }

    // Writes the difference between the jar and next.
    bool saveCookies(const std::vector<Cookie> &next) {
        for (const auto &old : jar)
            if (std::none_of(next.begin(), next.end(),
                             [&](const Cookie &c) { return old.identity(c); }) &&
                !erase(old))
                return false;
        for (const auto &c : next)
            if (std::find(jar.begin(), jar.end(), c) == jar.end() && !put(c)) return false;
        return true;
    }
};

Store::Store(const std::string &path, const std::string &durable)
    : impl(std::make_unique<Impl>(path, durable)) { }

Store::~Store() = default;

bool Store::available() { return impl->available(); }

void Store::save() { impl->save(); }

int64_t Store::version(std::string_view origin, Look look) {
    if (look != Look::Cached) impl->refresh(look == Look::Now);
    return Impl::lookup(impl->versions, origin);
}

bool Store::read(const std::string &origin, Items &output) {
    output.clear();
    if (!available() || !originValid(origin)) return false;
    Statement statement(impl->db,
                        "SELECT key,value FROM local_items WHERE origin=? ORDER BY ordinal",
                        origin);
    size_t bytes = 0;
    while (statement.next()) {
        int keyBytes = sqlite3_column_bytes(statement.value, 0),
            valueBytes = sqlite3_column_bytes(statement.value, 1);
        bytes += keyBytes + valueBytes;
        if (keyBytes % 2 || valueBytes % 2 || bytes > originQuota || output.size() >= 4096) {
            output.clear();
            return false;
        }
        output.emplace_back(statement.blob(0), statement.blob(1));
    }
    if (!statement.done()) output.clear();
    return statement.done();
}

bool Store::set(const std::string &origin, const std::u16string &key, const std::u16string &value) {
    if (!originValid(origin) || key.size() > originQuota / 2 ||
        value.size() > originQuota / 2 - key.size())
        return false;
    return impl->transact(origin, [&] {
        Statement old(
            impl->db,
            "SELECT length(key)+length(value),ordinal FROM local_items WHERE origin=? AND key=?",
            origin, key);
        bool found = old.next();
        int64_t oldBytes = found ? old.number(0) : 0, ordinal = found ? old.number(1) : 0;
        Statement own(impl->db,
                      "SELECT coalesce(sum(length(key)+length(value)),0),count(*),"
                      "coalesce(max(ordinal),0) FROM local_items WHERE origin=?",
                      origin);
        Statement total(impl->db, "SELECT coalesce(sum(length(key)+length(value)),0),count(*),"
                                  "count(DISTINCT origin) FROM local_items");
        if (!(found || old.done()) || !own.next() || !total.next()) return false;
        int64_t size = (key.size() + value.size()) * 2;
        if (own.number(0) - oldBytes + size > int64_t(originQuota) ||
            total.number(0) - oldBytes + size > int64_t(profileQuota) ||
            (!found && (own.number(2) == INT64_MAX || own.number(1) >= 4096 ||
                        total.number(1) >= 32768 || (!own.number(1) && total.number(2) >= 256))))
            return false;
        if (!found) ordinal = own.number(2) + 1;
        return run(impl->db, "INSERT OR REPLACE INTO local_items VALUES(?,?,?,?)", origin, key,
                   value, ordinal);
    });
}

bool Store::remove(const std::string &origin, const std::u16string &key) {
    if (!originValid(origin)) return false;
    return impl->transact(origin, [&] {
        return run(impl->db, "DELETE FROM local_items WHERE origin=? AND key=?", origin, key);
    });
}

bool Store::clear(const std::string &origin) {
    if (!originValid(origin)) return false;
    return impl->transact(
        origin, [&] { return run(impl->db, "DELETE FROM local_items WHERE origin=?", origin); });
}

bool Store::setCookie(const CookieContext &context, std::string_view header, int64_t now) {
    auto cookie = parseCookie(context, header, now);
    if (!cookie) return false;
    std::vector<Cookie> next;
    // The jar is current inside the write transaction, so the limits hold
    // whichever pages write at the same time.
    bool written = impl->transact("", [&] {
        if (!impl->catchUp() || impl->sequence >= INT64_MAX - 1) return false;
        next = impl->jar;
        return addCookie(next, context, *cookie, impl->sequence + 1, now) &&
               impl->saveCookies(next);
    });
    if (!written) return false;
    for (const auto &item : next) impl->sequence = std::max(impl->sequence, item.created);
    impl->jar = std::move(next);
    return true;
}

bool Store::clearCookies(std::string_view site) {
    std::vector<Cookie> next;
    bool written = impl->transact("", [&] {
        if (!impl->catchUp()) return false;
        next = impl->jar;
        std::erase_if(next, [&](const Cookie &c) { return registrableDomain(c.domain) == site; });
        return impl->saveCookies(next);
    });
    if (written) impl->jar = std::move(next);
    return written;
}

std::string Store::cookies(const CookieContext &context, int64_t now) {
    impl->refresh(false);
    return available() ? cookieHeader(impl->jar, context, now) : std::string();
}

sqlite3 *connect(const std::string &path) {
    sqlite3 *db = openDatabase(path);
    // As Store::Impl::initialize, but a database that no Store stamped yet
    // is left to the Store, which creates its tables.
    if (db && exec(db, "PRAGMA synchronous=OFF;PRAGMA max_page_count=1536;") &&
        readStamp(db) == ourStamp)
        return db;
    sqlite3_close(db);
    return nullptr;
}

int64_t storedBytes(sqlite3 *db, std::string_view origin, std::string_view partition) {
    Statement items(db, "SELECT coalesce(sum(length(key)+length(value)),0) FROM local_items "
                        "WHERE origin=?",
                    origin);
    int64_t records = cacheBytes(db, partition);
    if (!items.next() || records < 0) return -1;
    return items.number(0) + records;
}

int64_t cacheBytes(sqlite3 *db, std::string_view partition) {
    Statement records(db, "SELECT coalesce(sum(size),0) FROM cache_records WHERE cache IN "
                          "(SELECT id FROM caches WHERE partition=?)",
                      partition);
    return records.next() ? records.number(0) : -1;
}
}
