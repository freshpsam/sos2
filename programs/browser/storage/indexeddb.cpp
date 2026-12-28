// IndexedDB: WebCore's own database server (Modules/indexeddb/server) runs in
// the page's process, on its main thread (the page patch lets its backing
// stores live there), beside the IDBConnectionToServer that WebCore's client
// side uses (workers' requests reach it through IDBConnectionProxy). It keeps
// no JavaScript state, so another thread would only add copies of every
// request and result. Requests and results each pass a run loop turn later,
// as messages to and from WebKit's storage process would, so that no result
// arrives inside the call that asked for it. The server keeps every database
// in an SQLite database in memory (the page patch picks
// SQLiteMemoryIDBBackingStore), as a private window in WebKit does: a page's
// databases last while its process does, and pages, each in a process of its
// own, do not share them. Blob values are files in this process's temporary
// directory on /data (filesystem.cpp), which a transaction moves to its
// database's directory there as it commits: they go with their records, or
// with the database, once no Blob reads them (BlobDataFileReference), and
// what a process leaves, another removes. They may take as much of /data as
// an origin's other stores; the rest is never refused, as a page's memory
// quota bounds what its databases hold. navigator.storage.estimate() counts
// both.
#include "config.h"
#include "files.h"
#include "filesystem.h"
#include "origin_storage.h"
#include "storage.h"
#include <WebCore/BlobRegistryImpl.h>
#include <WebCore/ClientOrigin.h>
#include <WebCore/DatabaseProvider.h>
#include <WebCore/IDBConnectionToClient.h>
#include <WebCore/IDBConnectionToClientDelegate.h>
#include <WebCore/IDBConnectionToServer.h>
#include <WebCore/IDBConnectionToServerDelegate.h>
#include <WebCore/IDBCursorInfo.h>
#include <WebCore/IDBDatabaseNameAndVersion.h>
#include <WebCore/IDBError.h>
#include <WebCore/IDBGetAllRecordsData.h>
#include <WebCore/IDBGetRecordData.h>
#include <WebCore/IDBIndexInfo.h>
#include <WebCore/IDBIterateCursorData.h>
#include <WebCore/IDBKeyData.h>
#include <WebCore/IDBKeyRangeData.h>
#include <WebCore/IDBObjectStoreInfo.h>
#include <WebCore/IDBOpenRequestData.h>
#include <WebCore/IDBRequestData.h>
#include <WebCore/IDBResultData.h>
#include <WebCore/IDBServer.h>
#include <WebCore/IDBTransactionInfo.h>
#include <WebCore/IDBValue.h>
#include <WebCore/IndexKey.h>
#include <WebCore/PageConfiguration.h>
#include <WebCore/ProcessIdentifier.h>
#include <WebCore/UniqueIDBDatabaseConnection.h>
#include <pal/SessionID.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wtf/FileSystem.h>
#include <wtf/HashMap.h>
#include <wtf/MainThread.h>

namespace SOS2 {
using namespace WebCore;

namespace {
using IDBClient::IDBConnectionToServer;
using IDBServer::IDBConnectionToClient;
using IDBServer::UniqueIDBDatabaseConnection;

IDBServer::IDBServer &server();
IDBConnectionToServer &client();
// Of the value the server is asked to store: it did (didPutOrAdd), and there
// was no room for its Blobs (writeDatabaseBlobs).
bool stored = false, refused = false;

// An override that passes the call on to target on the next turn, as a message
// between WebKit's processes would.
#define PASS(target, name, parameters, ...)                                                        \
    void name parameters final {                                                                   \
        callOnMainRunLoop([=] { target().name(__VA_ARGS__); });                                    \
    }

#define FORWARD(...) PASS(server, __VA_ARGS__)

// What the page asks of the server, as WebKit's WebIDBConnectionToServer
// sends it to the storage process.
class Requests final : public IDBClient::IDBConnectionToServerDelegate,
                       public RefCounted<Requests> {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(Requests);

public:
    void ref() const final { RefCounted::ref(); }

    void deref() const final { RefCounted::deref(); }

private:
    std::optional<IDBConnectionIdentifier> identifier() const final {
        return Process::identifier();
    }

    FORWARD(deleteDatabase, (const IDBOpenRequestData &request), request)
    FORWARD(openDatabase, (const IDBOpenRequestData &request), request)
    FORWARD(abortTransaction, (const IDBResourceIdentifier &transaction), transaction)
    FORWARD(commitTransaction, (const IDBResourceIdentifier &transaction, uint64_t handled),
        transaction, handled)
    FORWARD(didFinishHandlingVersionChangeTransaction, (IDBDatabaseConnectionIdentifier connection,
        const IDBResourceIdentifier &transaction), connection, transaction)
    FORWARD(createObjectStore, (const IDBRequestData &request, const IDBObjectStoreInfo &info),
        request, info)
    FORWARD(deleteObjectStore, (const IDBRequestData &request, const String &name), request, name)
    FORWARD(renameObjectStore, (const IDBRequestData &request, IDBObjectStoreIdentifier store,
        const String &name), request, store, name)
    FORWARD(clearObjectStore, (const IDBRequestData &request, IDBObjectStoreIdentifier store),
        request, store)
    FORWARD(createIndex, (const IDBRequestData &request, const IDBIndexInfo &info), request, info)
    FORWARD(deleteIndex, (const IDBRequestData &request, IDBObjectStoreIdentifier store,
        const String &name), request, store, name)
    FORWARD(renameIndex, (const IDBRequestData &request, IDBObjectStoreIdentifier store,
        IDBIndexIdentifier index, const String &name), request, store, index, name)

    void putOrAdd(const IDBRequestData &request, const IDBKeyData &key, const IDBValue &value,
                  const IndexIDToIndexKeyMap &indexKeys,
                  const IndexedDB::ObjectStoreOverwriteMode mode) final {
        keepFileHandles(value);
        callOnMainRunLoop([=] {
            auto &paths = value.blobFilePaths();
            stored = false;
            refused = !paths.isEmpty() && paths[0].isEmpty();
            server().putOrAdd(request, key, value, indexKeys, mode);
            // The transaction has the files of a value it stored.
            if (!stored && !refused)
                for (auto &path : paths) FileSystem::deleteFile(path);
            refused = false;
        });
    }

    FORWARD(getRecord, (const IDBRequestData &request, const IDBGetRecordData &data), request, data)
    FORWARD(getAllRecords, (const IDBRequestData &request, const IDBGetAllRecordsData &data),
        request, data)
    FORWARD(getCount, (const IDBRequestData &request, const IDBKeyRangeData &range), request, range)
    FORWARD(deleteRecord, (const IDBRequestData &request, const IDBKeyRangeData &range), request,
        range)
    FORWARD(openCursor, (const IDBRequestData &request, const IDBCursorInfo &info), request, info)
    FORWARD(iterateCursor, (const IDBRequestData &request, const IDBIterateCursorData &data),
        request, data)
    FORWARD(establishTransaction, (IDBDatabaseConnectionIdentifier connection,
        const IDBTransactionInfo &info), connection, info)
    FORWARD(databaseConnectionPendingClose, (IDBDatabaseConnectionIdentifier connection),
        connection)
    FORWARD(databaseConnectionClosed, (IDBDatabaseConnectionIdentifier connection), connection)
    FORWARD(abortOpenAndUpgradeNeeded, (IDBDatabaseConnectionIdentifier connection,
        const std::optional<IDBResourceIdentifier> &transaction), connection, transaction)
    FORWARD(didFireVersionChangeEvent, (IDBDatabaseConnectionIdentifier connection,
        const IDBResourceIdentifier &request,
        const IndexedDB::ConnectionClosedOnBehalfOfServer closed), connection, request, closed)
    FORWARD(didGenerateIndexKeyForRecord, (const IDBResourceIdentifier &transaction,
        const IDBResourceIdentifier &request, const IDBIndexInfo &info, const IDBKeyData &key,
        const IndexKey &indexKey, std::optional<int64_t> record), transaction, request, info, key,
        indexKey, record)
    FORWARD(openDBRequestCancelled, (const IDBOpenRequestData &request), request)
    FORWARD(getAllDatabaseNamesAndVersions, (const IDBResourceIdentifier &request,
        const ClientOrigin &origin), Process::identifier(), request, origin)
};

#undef FORWARD
#define FORWARD(...) PASS(client, __VA_ARGS__)

// What the server answers, as WebKit's IDBStorageConnectionToClient sends it
// back to the web process.
class Results final : public IDBServer::IDBConnectionToClientDelegate {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(Results);
    WTF_OVERRIDE_DELETE_FOR_CHECKED_PTR(Results);

    std::optional<IDBConnectionIdentifier> identifier() const final {
        return Process::identifier();
    }

    FORWARD(didDeleteDatabase, (const IDBResultData &result), result)
    FORWARD(didOpenDatabase, (const IDBResultData &result), result)
    FORWARD(didAbortTransaction, (const IDBResourceIdentifier &transaction, const IDBError &error),
        transaction, error)
    FORWARD(didCommitTransaction, (const IDBResourceIdentifier &transaction, const IDBError &error),
        transaction, error)
    FORWARD(didCreateObjectStore, (const IDBResultData &result), result)
    FORWARD(didDeleteObjectStore, (const IDBResultData &result), result)
    FORWARD(didRenameObjectStore, (const IDBResultData &result), result)
    FORWARD(didClearObjectStore, (const IDBResultData &result), result)
    FORWARD(didCreateIndex, (const IDBResultData &result), result)
    FORWARD(didDeleteIndex, (const IDBResultData &result), result)
    FORWARD(didRenameIndex, (const IDBResultData &result), result)

    void didPutOrAdd(const IDBResultData &result) final {
        stored = result.error().isNull();
        callOnMainRunLoop([=] { client().didPutOrAdd(result); });
    }

    FORWARD(didGetRecord, (const IDBResultData &result), result)
    FORWARD(didGetAllRecords, (const IDBResultData &result), result)
    FORWARD(didGetCount, (const IDBResultData &result), result)
    FORWARD(didDeleteRecord, (const IDBResultData &result), result)
    FORWARD(didOpenCursor, (const IDBResultData &result), result)
    FORWARD(didIterateCursor, (const IDBResultData &result), result)

    void fireVersionChangeEvent(UniqueIDBDatabaseConnection &connection,
                                const IDBResourceIdentifier &request, uint64_t version) final {
        callOnMainRunLoop([=, connection = connection.identifier()] {
            client().fireVersionChangeEvent(connection, request, version);
        });
    }

    FORWARD(generateIndexKeyForRecord, (const IDBResourceIdentifier &request,
        const IDBIndexInfo &info, const std::optional<IDBKeyPath> &path, const IDBKeyData &key,
        const IDBValue &value, std::optional<int64_t> record), request, info, path, key, value,
        record)
    FORWARD(didStartTransaction, (const IDBResourceIdentifier &transaction, const IDBError &error),
        transaction, error)

    void didCloseFromServer(UniqueIDBDatabaseConnection &connection, const IDBError &error) final {
        callOnMainRunLoop([=, connection = connection.identifier()] {
            client().didCloseFromServer(connection, error);
        });
    }

    FORWARD(notifyOpenDBRequestBlocked, (const IDBResourceIdentifier &request, uint64_t oldVersion,
        uint64_t newVersion), request, oldVersion, newVersion)

    void didGetAllDatabaseNamesAndVersions(const IDBResourceIdentifier &request,
                                           Vector<IDBDatabaseNameAndVersion> &&list) final {
        callOnMainRunLoop([=, list = WTF::move(list)]() mutable {
            client().didGetAllDatabaseNamesAndVersions(request, WTF::move(list));
        });
    }
};

// The bytes the server's writes asked for, by origin: deletions do not count
// down, so this overstates what is kept.
HashMap<ClientOrigin, uint64_t> requested;

// The server's directory, which holds the files of Blob values: each comes in
// here (writeDatabaseBlobs), and its commit moves it to its database's folder.
// Made for the first: a page that stores none writes nothing to /data.
std::string blobDirectory() {
    auto directory = OriginStorage::temporaryPath();
    return directory.empty() ? directory : directory + "/idb";
}

// The process's one server and the connections to it, for every page in the
// process (a shared worker's included).
struct Databases {
    Ref<Requests> requests = adoptRef(*new Requests);
    Ref<IDBConnectionToServer> client =
        IDBConnectionToServer::create(requests, PAL::SessionID::defaultSessionID());
    Results results;
    Ref<IDBConnectionToClient> connection = IDBConnectionToClient::create(results);
    // Refused only for Blobs without room (see the top): the databases are in
    // memory, not on /data, and what they asked for stays counted after they
    // shrink or go.
    IDBServer::IDBServer server{String::fromUTF8(blobDirectory()),
                                [](const ClientOrigin &origin, uint64_t bytes) {
                                    if (!refused)
                                        requested.add(origin, 0).iterator->value += bytes;
                                    return !refused;
                                }};

    Databases() { server.registerConnection(connection); }
};

Databases &databases() {
    static Databases &instance = *new Databases;
    return instance;
}

IDBServer::IDBServer &server() { return databases().server; }

IDBConnectionToServer &client() { return databases().client; }

class Provider final : public DatabaseProvider {
    IDBConnectionToServer &idbConnectionToServerForSession(PAL::SessionID) final {
        return client();
    }
};

// A part of a Blob: bytes in memory, or a file's.
struct Piece {
    RefPtr<const DataSegment> data;
    RefPtr<BlobDataFileReference> file;
    uint64_t offset, length;
};

bool writeBlob(const std::string &path, const std::vector<Piece> &pieces) {
    int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return false;
    bool written = std::ranges::all_of(pieces, [&](auto &piece) {
        if (piece.file)
            return copyInto(fd, utf8(piece.file->path()).c_str(), piece.offset, piece.length);
        return writeAll(fd, piece.data->span().subspan(piece.offset, piece.length));
    });
    return !close(fd) && written;
}
} // namespace

int64_t databaseBlobBytes() { return treeBytes(blobDirectory()); }

void writeDatabaseBlobs(const BlobRegistryImpl &registry, const Vector<String> &urls,
                        CompletionHandler<void(Vector<String> &&)> &&done) {
    std::vector<std::vector<Piece>> blobs;
    uint64_t bytes = 0;
    for (auto &url : urls) {
        RefPtr blob = registry.blobDataFromURL(URL{url});
        if (!blob) return done({});
        auto &pieces = blobs.emplace_back();
        for (auto &item : blob->items()) {
            Piece piece{{}, {}, uint64_t(item.offset()), uint64_t(item.length())};
            item.switchOn([&](const DataSegment &data) { piece.data = &data; },
                          [&](BlobDataFileReference &file) { piece.file = &file; });
            bytes += piece.length;
            pieces.push_back(std::move(piece));
        }
    }
    OriginStorage::run(
        [blobs = std::move(blobs), bytes] {
            static unsigned number;
            Vector<String> paths;
            auto directory = OriginStorage::temporaryDirectory().empty() ? std::string()
                                                                         : blobDirectory();
            if (directory.empty() || !makeDirectory(directory)) return paths;
            // Without room, names of no file: the server then answers with a
            // QuotaExceededError, as sites expect (putOrAdd).
            if (!OriginStorage::allowBytes(databaseBlobBytes(), int64_t(bytes))) {
                paths.fill(emptyString(), blobs.size());
                return paths;
            }
            bool written = true;
            for (size_t i = 0; written && i < blobs.size(); ++i) {
                auto path = directory + "/b" + std::to_string(++number);
                written = writeBlob(path, blobs[i]);
                paths.append(String::fromUTF8(path));
            }
            if (!written)
                for (auto &path : std::exchange(paths, {})) FileSystem::deleteFile(path);
            return paths;
        },
        WTF::move(done));
}

void configureDatabases(PageConfiguration &configuration) {
    configuration.databaseProvider = adoptRef(*new Provider);
}

uint64_t indexedDBBytes(const ClientOrigin &origin) { return requested.get(origin); }

// The databases are in memory: closed, they are gone.
void clearIndexedDB(const ClientOrigin &origin) {
    server().closeDatabasesForOrigins(
        {origin.clientOrigin},
        [&](auto &, const ClientOrigin &database) { return database == origin; });
    requested.remove(origin);
}
} // namespace SOS2
