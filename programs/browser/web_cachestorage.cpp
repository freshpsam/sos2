// The Cache API's storage, which every page process shares through the
// profile's database (web_state.cpp): its caches table names an origin's
// caches by partition (OriginStorage::partition), and its cache_records table
// finds their records by URL and by what the Vary header of a response makes
// it depend on, so that matching reads no file. A record's request, response
// and body are a file, /data/caches/<record id>, written in the process's
// temporary directory and renamed into place inside the transaction that
// adds its row. So a cache that one page filled is found by the next one, in
// another process, and a body is in memory only as WebCore hands it over or
// as a page reads it back. WebCore calls from the page's thread and from
// workers' threads; the work runs on the storage queue (web_filesystem.h).
//
// Records count their padded size (WebCore pads opaque responses as WebKit
// does) against their partition's quota, which the origin private file
// system shares. A cache deleted while this process still uses it keeps its
// records until it no longer does, as in WebKit; pages of other processes
// that use it find it gone. A power loss can leave files that the saved
// database does not know, or rows whose files went: the first change to the
// caches after each boot removes both.
#include "config.h"
#include "web_cachestorage.h"
#include "web_filesystem.h"
#include "web_state.h"
#include "web_storage.h"
#include <WebCore/CacheQueryOptions.h>
#include <WebCore/CacheStorageConnection.h>
#include <WebCore/CacheStorageProvider.h>
#include <WebCore/ClientOrigin.h>
#include <WebCore/CrossOriginAccessControl.h>
#include <WebCore/DOMCacheEngine.h>
#include <WebCore/FetchHeaders.h>
#include <WebCore/FetchHeadersGuard.h>
#include <WebCore/FetchOptions.h>
#include <WebCore/FormData.h>
#include <WebCore/HTTPHeaderNames.h>
#include <WebCore/OriginAccessPatterns.h>
#include <WebCore/ProcessIdentifier.h>
#include <WebCore/ResourceError.h>
#include <WebCore/RetrieveRecordsOptions.h>
#include <WebCore/SecurityOrigin.h>
#include <WebCore/SharedBuffer.h>
#include <WebCore/WebCorePersistentCoders.h>
#include <wtf/MainThread.h>
#include <wtf/NativePromise.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/WorkQueue.h>
#include <wtf/persistence/PersistentCoders.h>
#include <wtf/persistence/PersistentDecoder.h>
#include <wtf/persistence/PersistentEncoder.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>

namespace SOS2 {
using namespace WebCore;
using DOMCacheEngine::CrossThreadRecord;
using DOMCacheEngine::Error;

namespace {
constexpr const char *recordRoot = "/data/caches";
// Made by the first change to the caches after boot, once it swept them.
constexpr const char *sweptMark = "/session/caches-swept";
using Headers = Vector<std::pair<String, String>>;
template <typename T> using Result = Expected<T, Error>;

std::string recordPath(int64_t id) { return std::string(recordRoot) + '/' + std::to_string(id); }

// What records are found by: the URL without its query and fragment, as
// WebKit keys them.
std::string keyOf(const URL &url) {
    URL key = url;
    key.removeQueryAndFragmentIdentifier();
    return utf8(key.string());
}

DOMCacheIdentifier cacheIdentifier(int64_t id) {
    return {AtomicObjectIdentifier<DOMCacheIdentifierType>(uint64_t(id)), Process::identifier()};
}

// What a record's matches depend on besides its URL: the request's values of
// the headers that its response's Vary header names, as WebKit's
// CacheStorageRecordInformation::updateVaryHeaders finds them, but with the
// names trimmed as queryCacheMatch reads Vary. Nothing for an opaque
// response, whose headers are hidden.
Vector<uint8_t> varyOf(const CrossThreadRecord &record) {
    auto value = record.response.httpHeaderFields.get(HTTPHeaderName::Vary);
    auto tainting = record.response.tainting;
    if (value.isNull() || tainting == ResourceResponse::Tainting::Opaque ||
        tainting == ResourceResponse::Tainting::Opaqueredirect)
        return {};
    bool star = false;
    Headers headers;
    value.split(',', [&](StringView part) {
        auto name = part.trim(isASCIIWhitespaceWithoutFF<char16_t>);
        if (name == "*"_s) star = true;
        else if (!name.isEmpty())
            headers.append({name.toString(), record.request.httpHeaderField(name)});
    });
    if (!star && headers.isEmpty()) return {};
    WTF::Persistence::Encoder encoder;
    encoder << star << headers;
    return Vector<uint8_t>(encoder.span());
}

bool matches(const ResourceRequest &request, const std::string &url, std::span<const uint8_t> vary,
             const CacheQueryOptions &options) {
    bool star = false;
    Headers list;
    if (!vary.empty() && !options.ignoreVary) {
        WTF::Persistence::Decoder decoder(vary);
        if (!next(decoder, star) || !next(decoder, list)) return false;
    }
    HashMap<String, String> headers;
    for (auto &[name, value] : list) headers.set(name, value);
    return DOMCacheEngine::queryCacheMatch(
        request, URL(String::fromUTF8(std::span<const char>(url.data(), url.size()))), star,
        headers, options);
}

struct Row {
    int64_t id, size;
};

// The records of cache that request matches, oldest first.
std::optional<std::vector<Row>> find(sqlite3 *db, int64_t cache, const ResourceRequest &request,
                                     const CacheQueryOptions &options) {
    std::vector<Row> result;
    if (!options.ignoreMethod && request.httpMethod() != "GET"_s) return result;
    State::Statement rows(db, "SELECT id,url,vary,size FROM cache_records WHERE cache=? AND key=? "
                              "ORDER BY id");
    rows.number(1, cache);
    rows.text(2, keyOf(request.url()));
    int status;
    while ((status = rows.step()) == SQLITE_ROW)
        if (matches(request, rows.text(1), rows.bytes(2), options))
            result.push_back({rows.number(0), rows.number(3)});
    if (status != SQLITE_DONE) return std::nullopt;
    return result;
}

// A record's file starts with the size of its header, which holds the
// request, its options and the response as WebKit's Cache API store encodes
// them (CacheStorageDiskStore's encodeRecordHeader); the body follows.
Vector<uint8_t> encodeHeader(const CrossThreadRecord &record, bool hasBody) {
    WTF::Persistence::Encoder encoder;
    encoder << record.requestHeadersGuard << record.request;
    record.options.encodePersistent(encoder);
    encoder << record.referrer << record.responseHeadersGuard << record.response << hasBody
            << record.responseBodySize;
    encoder.encodeChecksum();
    return Vector<uint8_t>(encoder.span());
}

// Writes a record's file at path: 0, or why it failed.
int writeRecord(const std::string &path, const CrossThreadRecord &record) {
    bool hasBody = !std::holds_alternative<std::nullptr_t>(record.responseBody);
    auto encoded = encodeHeader(record, hasBody);
    uint32_t length = encoded.size();
    const uint8_t size[4] = {uint8_t(length), uint8_t(length >> 8), uint8_t(length >> 16),
                             uint8_t(length >> 24)};
    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return errno;
    bool written = writeAll(fd, size) && writeAll(fd, encoded.span());
    WTF::switchOn(
        record.responseBody, [](std::nullptr_t) {},
        [&](const Ref<FormData> &form) {
            written = written && writeAll(fd, form->flatten().span());
        },
        [&](const Ref<SharedBuffer> &buffer) {
            buffer->forEachSegment([&](std::span<const uint8_t> segment) {
                written = written && writeAll(fd, segment);
            });
        });
    int failure = written ? 0 : errno ? errno : EIO;
    if (::close(fd) && !failure) failure = errno ? errno : EIO;
    return failure;
}

// Reads a record, with its response and body when the page wants them;
// nothing if its file went meanwhile or does not read.
std::optional<CrossThreadRecord> load(int64_t id, bool withResponse) {
    int fd = ::open(recordPath(id).c_str(), O_RDONLY);
    if (fd < 0) return std::nullopt;
    uint8_t size[4];
    struct stat info;
    Vector<uint8_t> data;
    uint64_t length = 0;
    if (readAll(fd, size) && !fstat(fd, &info)) {
        length = size[0] | size[1] << 8 | size[2] << 16 | uint32_t(size[3]) << 24;
        if (4 + length <= uint64_t(info.st_size)) {
            data.grow(length);
            if (!readAll(fd, data.mutableSpan())) data.clear();
        }
    }
    WTF::Persistence::Decoder decoder(data.span());
    FetchHeadersGuard requestGuard{}, responseGuard{};
    ResourceRequest request;
    FetchOptions options;
    String referrer;
    ResourceResponseData response{};
    bool hasBody = false;
    uint64_t bodySize = 0;
    bool valid = !data.isEmpty() && next(decoder, requestGuard) && next(decoder, request) &&
                 FetchOptions::decodePersistent(decoder, options) && next(decoder, referrer) &&
                 next(decoder, responseGuard) && next(decoder, response) &&
                 next(decoder, hasBody) && next(decoder, bodySize) && decoder.verifyChecksum();
    DOMCacheEngine::ResponseBody body = nullptr;
    if (valid && withResponse && hasBody) {
        Vector<uint8_t> bytes;
        bytes.grow(uint64_t(info.st_size) - 4 - length);
        valid = readAll(fd, bytes.mutableSpan());
        body = SharedBuffer::create(WTF::move(bytes));
    }
    ::close(fd);
    if (!valid) return std::nullopt;
    if (!withResponse) response = {};
    return CrossThreadRecord(uint64_t(id), 0, requestGuard, WTF::move(request), WTF::move(options),
                             WTF::move(referrer), responseGuard, WTF::move(response),
                             WTF::move(body), withResponse ? bodySize : 0);
}

void unlinkRecords(const std::vector<int64_t> &ids) {
    for (auto id : ids) unlink(recordPath(id).c_str());
}

bool dropRecord(sqlite3 *db, int64_t id) {
    State::Statement drop(db, "DELETE FROM cache_records WHERE id=?");
    drop.number(1, id);
    return drop.step() == SQLITE_DONE;
}

// The names of the record files, empty if there are none yet; nothing if
// they could not all be read.
std::optional<std::vector<std::string>> recordFiles() {
    std::vector<std::string> names;
    DIR *dir = opendir(recordRoot);
    if (!dir) return errno == ENOENT ? std::optional(names) : std::nullopt;
    errno = 0;
    while (auto *entry = readdir(dir))
        if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, ".."))
            names.emplace_back(entry->d_name);
    bool complete = !errno;
    closedir(dir);
    return complete ? std::optional(names) : std::nullopt;
}

// Once a boot, before the first change: files that no record names (written
// after the database was last saved, before a power loss or a page's crash)
// go, and so do records whose files went.
void sweep(sqlite3 *db) {
    static bool swept;
    if (swept || !State::exec(db, "BEGIN IMMEDIATE")) return;
    bool done = !access(sweptMark, F_OK);
    if (!done) {
        std::set<int64_t> rows, files;
        int status;
        {
            State::Statement all(db, "SELECT id FROM cache_records");
            while ((status = all.step()) == SQLITE_ROW) rows.insert(all.number(0));
        }
        auto names = recordFiles();
        done = status == SQLITE_DONE && names;
        for (size_t i = 0; done && i < names->size(); ++i) {
            auto &name = (*names)[i];
            char *end;
            long long id = std::strtoll(name.c_str(), &end, 10);
            if (!*end && name == std::to_string(id) && rows.count(id)) files.insert(id);
            else unlink((std::string(recordRoot) + '/' + name).c_str());
        }
        for (auto id : rows)
            if (!files.count(id)) done = done && dropRecord(db, id);
        int fd = done ? ::open(sweptMark, O_WRONLY | O_CREAT, 0600) : -1;
        done = fd >= 0 && !::close(fd);
    }
    if (State::commit(db, done)) swept = true;
    else unlink(sweptMark);
}

// The caches the pages of this process use, which keep their records once
// deleted until none does.
std::map<int64_t, unsigned> references;

// Removes a deleted cache and its records.
void purge(sqlite3 *db, int64_t cache) {
    if (!State::exec(db, "BEGIN IMMEDIATE")) return;
    std::vector<int64_t> ids;
    bool done;
    {
        State::Statement removed(db, "SELECT 1 FROM caches WHERE id=? AND name IS NULL");
        removed.number(1, cache);
        State::Statement records(db, "SELECT id FROM cache_records WHERE cache=?");
        records.number(1, cache);
        done = removed.step() == SQLITE_ROW;
        while (done && records.step() == SQLITE_ROW) ids.push_back(records.number(0));
    }
    if (done) {
        State::Statement drop(db, "DELETE FROM cache_records WHERE cache=?");
        drop.number(1, cache);
        State::Statement forget(db, "DELETE FROM caches WHERE id=?");
        forget.number(1, cache);
        done = drop.step() == SQLITE_DONE && forget.step() == SQLITE_DONE;
    }
    if (State::commit(db, done)) unlinkRecords(ids);
}

void release(int64_t cache) {
    auto at = references.find(cache);
    if (at == references.end() || --at->second) return;
    references.erase(at);
    if (sqlite3 *db = OriginStorage::database()) purge(db, cache);
}

Result<DOMCacheEngine::CacheIdentifierOperationResult> openCache(const std::string &partition,
                                                                 const std::u16string &name) {
    sqlite3 *db = OriginStorage::database();
    if (!db) return makeUnexpected(Error::Internal);
    State::Statement add(db, "INSERT OR IGNORE INTO caches(partition,name) VALUES(?,?)");
    add.text(1, partition);
    add.blob(2, name);
    State::Statement find(db, "SELECT id FROM caches WHERE partition=? AND name=?");
    find.text(1, partition);
    find.blob(2, name);
    if (add.step() != SQLITE_DONE || find.step() != SQLITE_ROW)
        return makeUnexpected(Error::WriteDisk);
    return DOMCacheEngine::CacheIdentifierOperationResult{cacheIdentifier(find.number(0)), false};
}

Result<bool> removeCache(int64_t cache) {
    sqlite3 *db = OriginStorage::database();
    if (!db) return makeUnexpected(Error::Internal);
    State::Statement forget(db, "UPDATE caches SET name=NULL WHERE id=? AND name IS NOT NULL");
    forget.number(1, cache);
    if (forget.step() != SQLITE_DONE) return makeUnexpected(Error::WriteDisk);
    bool removed = sqlite3_changes(db) > 0;
    if (removed && !references.count(cache)) purge(db, cache);
    return removed;
}

Result<DOMCacheEngine::CacheInfos> listCaches(const std::string &partition) {
    sqlite3 *db = OriginStorage::database();
    if (!db) return makeUnexpected(Error::Internal);
    State::Statement rows(db, "SELECT id,name FROM caches WHERE partition=? AND name IS NOT NULL "
                              "ORDER BY id");
    rows.text(1, partition);
    Vector<DOMCacheEngine::CacheInfo> infos;
    int status;
    while ((status = rows.step()) == SQLITE_ROW) {
        auto name = rows.blob(1);
        infos.append({cacheIdentifier(rows.number(0)),
                      String(std::span<const char16_t>(name.data(), name.size()))});
    }
    if (status != SQLITE_DONE) return makeUnexpected(Error::ReadDisk);
    // Other processes change the list unseen: each answer is news to WebCore.
    static uint64_t updates;
    return DOMCacheEngine::CacheInfos{WTF::move(infos), ++updates};
}

Result<Vector<CrossThreadRecord>> retrieve(int64_t cache, const RetrieveRecordsOptions &options) {
    sqlite3 *db = OriginStorage::database();
    if (!db) return makeUnexpected(Error::Internal);
    std::vector<Row> rows;
    if (options.request.url().isNull()) {
        State::Statement all(db, "SELECT id,size FROM cache_records WHERE cache=? ORDER BY id");
        all.number(1, cache);
        int status;
        while ((status = all.step()) == SQLITE_ROW) rows.push_back({all.number(0), all.number(1)});
        if (status != SQLITE_DONE) return makeUnexpected(Error::ReadDisk);
    } else {
        auto found = find(db, cache, options.request,
                          {options.ignoreSearch, options.ignoreMethod, options.ignoreVary});
        if (!found) return makeUnexpected(Error::ReadDisk);
        rows = WTF::move(*found);
    }
    Vector<CrossThreadRecord> records;
    for (auto &row : rows) {
        auto record = load(row.id, options.shouldProvideResponse);
        if (!record) continue;
        auto &response = record->response;
        if (response.type == ResourceResponse::Type::Opaque &&
            validateCrossOriginResourcePolicy(
                options.crossOriginEmbedderPolicy.value, options.sourceOrigin.get(),
                record->request.url(), false, response.url,
                response.httpHeaderFields.get(HTTPHeaderName::CrossOriginResourcePolicy),
                ForNavigation::No, EmptyOriginAccessPatterns::singleton()))
            return makeUnexpected(Error::CORP);
        records.append(WTF::move(*record));
    }
    return records;
}

Result<Vector<uint64_t>> removeRecords(int64_t cache, const ResourceRequest &request,
                                       const CacheQueryOptions &options) {
    sqlite3 *db = OriginStorage::database();
    if (!db) return makeUnexpected(Error::Internal);
    sweep(db);
    if (!State::exec(db, "BEGIN IMMEDIATE")) return makeUnexpected(Error::WriteDisk);
    auto found = find(db, cache, request, options);
    bool done = !!found;
    std::vector<int64_t> ids;
    Vector<uint64_t> result;
    for (size_t i = 0; done && i < found->size(); ++i) {
        ids.push_back((*found)[i].id);
        result.append((*found)[i].id);
        done = dropRecord(db, (*found)[i].id);
    }
    if (!State::commit(db, done)) return makeUnexpected(Error::WriteDisk);
    unlinkRecords(ids);
    return result;
}

Result<Vector<uint64_t>> put(int64_t cache, const Vector<CrossThreadRecord> &records) {
    sqlite3 *db = OriginStorage::database();
    if (!db) return makeUnexpected(Error::Internal);
    std::string partition;
    {
        State::Statement owner(db, "SELECT partition FROM caches WHERE id=?");
        owner.number(1, cache);
        if (owner.step() != SQLITE_ROW) return makeUnexpected(Error::Internal);
        partition = owner.text(0);
    }
    // A record replaces those that its request matches, so the quota sees
    // what the batch adds less what it replaces, before the bodies are
    // written. Deduplicate replaced rows across batch items so the same row
    // cannot be subtracted more than once.
    int64_t growth = 0;
    std::set<int64_t> countedReplaced;
    for (auto &record : records) {
        auto replaced = find(db, cache, record.request, {});
        if (!replaced) return makeUnexpected(Error::ReadDisk);
        growth += record.responseBodySize;
        for (auto &row : *replaced)
            if (countedReplaced.insert(row.id).second) growth -= row.size;
    }
    if (!OriginStorage::allow(partition, growth)) return makeUnexpected(Error::QuotaExceeded);
    auto directory = OriginStorage::temporaryDirectory();
    if (directory.empty() || (mkdir(recordRoot, 0700) && errno != EEXIST))
        return makeUnexpected(Error::WriteDisk);
    static unsigned temporaries;
    std::vector<std::string> written;
    auto discard = [&] {
        for (auto &path : written) unlink(path.c_str());
    };
    for (auto &record : records) {
        written.push_back(directory + "/c" + std::to_string(++temporaries));
        if (int failure = writeRecord(written.back(), record)) {
            discard();
            return makeUnexpected(failure == ENOSPC ? Error::QuotaExceeded : Error::WriteDisk);
        }
    }
    sweep(db);
    if (!State::exec(db, "BEGIN IMMEDIATE")) {
        discard();
        return makeUnexpected(Error::WriteDisk);
    }
    // Inside the transaction, the renamed files have rows when it commits
    // and none when it does not.
    bool done;
    {
        State::Statement exists(db, "SELECT 1 FROM caches WHERE id=?");
        exists.number(1, cache);
        done = exists.step() == SQLITE_ROW;
    }
    int failure = SQLITE_OK;
    std::vector<int64_t> replaced, placed;
    Vector<uint64_t> result;
    for (size_t i = 0; done && i < records.size(); ++i) {
        auto &record = records[i];
        auto found = find(db, cache, record.request, {});
        done = !!found;
        for (size_t j = 0; done && j < found->size(); ++j) {
            replaced.push_back((*found)[j].id);
            done = dropRecord(db, (*found)[j].id);
        }
        if (!done) break;
        State::Statement add(db, "INSERT INTO cache_records(cache,key,url,vary,size) "
                                 "VALUES(?,?,?,?,?)");
        add.number(1, cache);
        add.text(2, keyOf(record.request.url()));
        add.text(3, utf8(record.request.url().string()));
        auto vary = varyOf(record);
        add.bytes(4, vary.span());
        add.number(5, int64_t(record.responseBodySize));
        failure = add.step();
        int64_t id = sqlite3_last_insert_rowid(db);
        done = failure == SQLITE_DONE && !rename(written[i].c_str(), recordPath(id).c_str());
        if (done) placed.push_back(id);
        result.append(id);
    }
    if (State::commit(db, done)) {
        unlinkRecords(replaced);
        return result;
    }
    unlinkRecords(placed);
    discard();
    // The database is full: cookies and local storage share its 6 MiB.
    return makeUnexpected(failure == SQLITE_FULL ? Error::QuotaExceeded : Error::WriteDisk);
}

int64_t cacheOf(DOMCacheIdentifier identifier) { return identifier.object().toRawValue(); }

// Settles one of WebCore's promises with what work returns on the queue,
// without copying it again for the thread that waits, as WebKit's IPC does
// not: nothing on the queue keeps a reference to it.
template <typename Promise, typename Work> Ref<Promise> later(Work &&work) {
    typename Promise::Producer producer;
    Ref<Promise> promise = producer.promise();
    OriginStorage::queue().dispatch(
        [producer = WTF::move(producer), work = std::forward<Work>(work)]() mutable {
            producer.settleWithFunction([result = work()]() mutable { return WTF::move(result); });
        });
    return promise;
}

// One for the process: WebCore uses it from every thread that has caches,
// and it pads each opaque response once.
class Connection final : public CacheStorageConnection {
public:
    static Ref<Connection> create() { return adoptRef(*new Connection); }

private:
    Ref<OpenPromise> open(const ClientOrigin &origin, const String &name) final {
        return later<OpenPromise>([partition = OriginStorage::partition(origin),
                                   name = utf16(name)] { return openCache(partition, name); });
    }

    Ref<RemovePromise> remove(DOMCacheIdentifier identifier) final {
        return later<RemovePromise>([cache = cacheOf(identifier)] { return removeCache(cache); });
    }

    Ref<RetrieveCachesPromise> retrieveCaches(const ClientOrigin &origin, uint64_t) final {
        return later<RetrieveCachesPromise>(
            [partition = OriginStorage::partition(origin)] { return listCaches(partition); });
    }

    Ref<RetrieveRecordsPromise> retrieveRecords(DOMCacheIdentifier identifier,
                                                RetrieveRecordsOptions &&options) final {
        return later<RetrieveRecordsPromise>(
            [cache = cacheOf(identifier), options = WTF::move(options).isolatedCopy()] {
                return retrieve(cache, options);
            });
    }

    Ref<BatchPromise> batchDeleteOperation(DOMCacheIdentifier identifier,
                                           const ResourceRequest &request,
                                           CacheQueryOptions &&options) final {
        return later<BatchPromise>([cache = cacheOf(identifier), request = request.isolatedCopy(),
                                    options] { return removeRecords(cache, request, options); });
    }

    Ref<BatchPromise> batchPutOperation(DOMCacheIdentifier identifier,
                                        Vector<CrossThreadRecord> &&records) final {
        return later<BatchPromise>([cache = cacheOf(identifier), records = WTF::move(records)] {
            return put(cache, records);
        });
    }

    void reference(DOMCacheIdentifier identifier) final {
        OriginStorage::queue().dispatch([cache = cacheOf(identifier)] { ++references[cache]; });
    }

    void dereference(DOMCacheIdentifier identifier) final {
        OriginStorage::queue().dispatch([cache = cacheOf(identifier)] { release(cache); });
    }

    // WebKit keeps an origin's caches in memory meanwhile; they stay in the
    // database here.
    void lockStorage(const ClientOrigin &) final { }

    void unlockStorage(const ClientOrigin &) final { }
};

class Provider final : public CacheStorageProvider {
    // WebCore asks on the main thread, for the page or for a worker.
    Ref<CacheStorageConnection> createCacheStorageConnection() final {
        openProfile();
        static NeverDestroyed<Ref<Connection>> connection(Connection::create());
        return connection.get();
    }
};
} // namespace

CacheStorageProvider &cacheStorageProvider() {
    static NeverDestroyed<Ref<Provider>> provider(adoptRef(*new Provider));
    return provider.get();
}

void clearCacheStorage(const ClientOrigin &origin) {
    OriginStorage::queue().dispatch([partition = OriginStorage::partition(origin)] {
        sqlite3 *db = OriginStorage::database();
        if (!db) return;
        std::vector<int64_t> caches;
        {
            State::Statement rows(db, "SELECT id FROM caches WHERE partition=? AND name IS NOT NULL");
            rows.text(1, partition);
            while (rows.step() == SQLITE_ROW) caches.push_back(rows.number(0));
        }
        for (auto cache : caches) (void)removeCache(cache);
    });
}

void matchCacheStorage(const ClientOrigin &origin, const ResourceRequest &request,
                       const String &cacheName, const CrossOriginEmbedderPolicy &coep,
                       Function<void(std::optional<CrossThreadRecord> &&)> &&done) {
    openProfile();
    OriginStorage::run(
        [partition = OriginStorage::partition(origin), source = origin.clientOrigin.isolatedCopy(),
         request = request.isolatedCopy(), cacheName = cacheName.isolatedCopy(),
         coep = coep.isolatedCopy()]() mutable {
            std::optional<CrossThreadRecord> found;
            RetrieveRecordsOptions options{.request = WTF::move(request),
                                           .crossOriginEmbedderPolicy = WTF::move(coep),
                                           .sourceOrigin = source.securityOrigin()};
            if (auto caches = listCaches(partition)) {
                for (auto &info : caches->infos) {
                    if (!cacheName.isEmpty() && info.name != cacheName) continue;
                    auto records = retrieve(cacheOf(info.identifier), options);
                    if (records && !records->isEmpty()) {
                        found = WTF::move(records->first());
                        break;
                    }
                }
            }
            return found;
        },
        WTF::move(done));
}
}
