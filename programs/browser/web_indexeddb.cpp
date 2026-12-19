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
// own, do not share them. The files of Blob values, which the blob registry
// writes (writeBlobsToTemporaryFilesForIndexedDB), go to a directory for each
// database under the server's, in this process's temporary directory on /data
// (web_filesystem.cpp): the database removes them with its records, or with
// itself, and another process once this one ended. Space is counted for
// navigator.storage.estimate() but never refused: a page's memory quota
// bounds what its databases hold.
#include "config.h"
#include "web_filesystem.h"
#include "web_storage.h"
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

    void deleteDatabase(const IDBOpenRequestData &request) final {
        callOnMainRunLoop([=] { server().deleteDatabase(request); });
    }

    void openDatabase(const IDBOpenRequestData &request) final {
        callOnMainRunLoop([=] { server().openDatabase(request); });
    }

    void abortTransaction(const IDBResourceIdentifier &transaction) final {
        callOnMainRunLoop([=] { server().abortTransaction(transaction); });
    }

    void commitTransaction(const IDBResourceIdentifier &transaction, uint64_t handled) final {
        callOnMainRunLoop([=] { server().commitTransaction(transaction, handled); });
    }

    void didFinishHandlingVersionChangeTransaction(IDBDatabaseConnectionIdentifier connection,
                                                   const IDBResourceIdentifier &transaction) final {
        callOnMainRunLoop(
            [=] { server().didFinishHandlingVersionChangeTransaction(connection, transaction); });
    }

    void createObjectStore(const IDBRequestData &request, const IDBObjectStoreInfo &info) final {
        callOnMainRunLoop([=] { server().createObjectStore(request, info); });
    }

    void deleteObjectStore(const IDBRequestData &request, const String &name) final {
        callOnMainRunLoop([=] { server().deleteObjectStore(request, name); });
    }

    void renameObjectStore(const IDBRequestData &request, IDBObjectStoreIdentifier store,
                           const String &name) final {
        callOnMainRunLoop([=] { server().renameObjectStore(request, store, name); });
    }

    void clearObjectStore(const IDBRequestData &request, IDBObjectStoreIdentifier store) final {
        callOnMainRunLoop([=] { server().clearObjectStore(request, store); });
    }

    void createIndex(const IDBRequestData &request, const IDBIndexInfo &info) final {
        callOnMainRunLoop([=] { server().createIndex(request, info); });
    }

    void deleteIndex(const IDBRequestData &request, IDBObjectStoreIdentifier store,
                     const String &name) final {
        callOnMainRunLoop([=] { server().deleteIndex(request, store, name); });
    }

    void renameIndex(const IDBRequestData &request, IDBObjectStoreIdentifier store,
                     IDBIndexIdentifier index, const String &name) final {
        callOnMainRunLoop([=] { server().renameIndex(request, store, index, name); });
    }

    void putOrAdd(const IDBRequestData &request, const IDBKeyData &key, const IDBValue &value,
                  const IndexIDToIndexKeyMap &indexKeys,
                  const IndexedDB::ObjectStoreOverwriteMode mode) final {
        keepFileHandles(value);
        callOnMainRunLoop([=] { server().putOrAdd(request, key, value, indexKeys, mode); });
    }

    void getRecord(const IDBRequestData &request, const IDBGetRecordData &data) final {
        callOnMainRunLoop([=] { server().getRecord(request, data); });
    }

    void getAllRecords(const IDBRequestData &request, const IDBGetAllRecordsData &data) final {
        callOnMainRunLoop([=] { server().getAllRecords(request, data); });
    }

    void getCount(const IDBRequestData &request, const IDBKeyRangeData &range) final {
        callOnMainRunLoop([=] { server().getCount(request, range); });
    }

    void deleteRecord(const IDBRequestData &request, const IDBKeyRangeData &range) final {
        callOnMainRunLoop([=] { server().deleteRecord(request, range); });
    }

    void openCursor(const IDBRequestData &request, const IDBCursorInfo &info) final {
        callOnMainRunLoop([=] { server().openCursor(request, info); });
    }

    void iterateCursor(const IDBRequestData &request, const IDBIterateCursorData &data) final {
        callOnMainRunLoop([=] { server().iterateCursor(request, data); });
    }

    void establishTransaction(IDBDatabaseConnectionIdentifier connection,
                              const IDBTransactionInfo &info) final {
        callOnMainRunLoop([=] { server().establishTransaction(connection, info); });
    }

    void databaseConnectionPendingClose(IDBDatabaseConnectionIdentifier connection) final {
        callOnMainRunLoop([=] { server().databaseConnectionPendingClose(connection); });
    }

    void databaseConnectionClosed(IDBDatabaseConnectionIdentifier connection) final {
        callOnMainRunLoop([=] { server().databaseConnectionClosed(connection); });
    }

    void abortOpenAndUpgradeNeeded(IDBDatabaseConnectionIdentifier connection,
                                   const std::optional<IDBResourceIdentifier> &transaction) final {
        callOnMainRunLoop([=] { server().abortOpenAndUpgradeNeeded(connection, transaction); });
    }

    void didFireVersionChangeEvent(IDBDatabaseConnectionIdentifier connection,
                                   const IDBResourceIdentifier &request,
                                   const IndexedDB::ConnectionClosedOnBehalfOfServer closed) final {
        callOnMainRunLoop([=] { server().didFireVersionChangeEvent(connection, request, closed); });
    }

    void didGenerateIndexKeyForRecord(const IDBResourceIdentifier &transaction,
                                      const IDBResourceIdentifier &request,
                                      const IDBIndexInfo &info, const IDBKeyData &key,
                                      const IndexKey &indexKey,
                                      std::optional<int64_t> record) final {
        callOnMainRunLoop([=] {
            server().didGenerateIndexKeyForRecord(transaction, request, info, key, indexKey,
                                                  record);
        });
    }

    void openDBRequestCancelled(const IDBOpenRequestData &request) final {
        callOnMainRunLoop([=] { server().openDBRequestCancelled(request); });
    }

    void getAllDatabaseNamesAndVersions(const IDBResourceIdentifier &request,
                                        const ClientOrigin &origin) final {
        callOnMainRunLoop([=] {
            server().getAllDatabaseNamesAndVersions(Process::identifier(), request, origin);
        });
    }
};

// What the server answers, as WebKit's IDBStorageConnectionToClient sends it
// back to the web process.
class Results final : public IDBServer::IDBConnectionToClientDelegate {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(Results);
    WTF_OVERRIDE_DELETE_FOR_CHECKED_PTR(Results);

    std::optional<IDBConnectionIdentifier> identifier() const final {
        return Process::identifier();
    }

    void didDeleteDatabase(const IDBResultData &result) final {
        callOnMainRunLoop([=] { client().didDeleteDatabase(result); });
    }

    void didOpenDatabase(const IDBResultData &result) final {
        callOnMainRunLoop([=] { client().didOpenDatabase(result); });
    }

    void didAbortTransaction(const IDBResourceIdentifier &transaction,
                             const IDBError &error) final {
        callOnMainRunLoop([=] { client().didAbortTransaction(transaction, error); });
    }

    void didCommitTransaction(const IDBResourceIdentifier &transaction,
                              const IDBError &error) final {
        callOnMainRunLoop([=] { client().didCommitTransaction(transaction, error); });
    }

    void didCreateObjectStore(const IDBResultData &result) final {
        callOnMainRunLoop([=] { client().didCreateObjectStore(result); });
    }

    void didDeleteObjectStore(const IDBResultData &result) final {
        callOnMainRunLoop([=] { client().didDeleteObjectStore(result); });
    }

    void didRenameObjectStore(const IDBResultData &result) final {
        callOnMainRunLoop([=] { client().didRenameObjectStore(result); });
    }

    void didClearObjectStore(const IDBResultData &result) final {
        callOnMainRunLoop([=] { client().didClearObjectStore(result); });
    }

    void didCreateIndex(const IDBResultData &result) final {
        callOnMainRunLoop([=] { client().didCreateIndex(result); });
    }

    void didDeleteIndex(const IDBResultData &result) final {
        callOnMainRunLoop([=] { client().didDeleteIndex(result); });
    }

    void didRenameIndex(const IDBResultData &result) final {
        callOnMainRunLoop([=] { client().didRenameIndex(result); });
    }

    void didPutOrAdd(const IDBResultData &result) final {
        callOnMainRunLoop([=] { client().didPutOrAdd(result); });
    }

    void didGetRecord(const IDBResultData &result) final {
        callOnMainRunLoop([=] { client().didGetRecord(result); });
    }

    void didGetAllRecords(const IDBResultData &result) final {
        callOnMainRunLoop([=] { client().didGetAllRecords(result); });
    }

    void didGetCount(const IDBResultData &result) final {
        callOnMainRunLoop([=] { client().didGetCount(result); });
    }

    void didDeleteRecord(const IDBResultData &result) final {
        callOnMainRunLoop([=] { client().didDeleteRecord(result); });
    }

    void didOpenCursor(const IDBResultData &result) final {
        callOnMainRunLoop([=] { client().didOpenCursor(result); });
    }

    void didIterateCursor(const IDBResultData &result) final {
        callOnMainRunLoop([=] { client().didIterateCursor(result); });
    }

    void fireVersionChangeEvent(UniqueIDBDatabaseConnection &connection,
                                const IDBResourceIdentifier &request, uint64_t version) final {
        callOnMainRunLoop([=, connection = connection.identifier()] {
            client().fireVersionChangeEvent(connection, request, version);
        });
    }

    void generateIndexKeyForRecord(const IDBResourceIdentifier &request, const IDBIndexInfo &info,
                                   const std::optional<IDBKeyPath> &path, const IDBKeyData &key,
                                   const IDBValue &value, std::optional<int64_t> record) final {
        callOnMainRunLoop(
            [=] { client().generateIndexKeyForRecord(request, info, path, key, value, record); });
    }

    void didStartTransaction(const IDBResourceIdentifier &transaction,
                             const IDBError &error) final {
        callOnMainRunLoop([=] { client().didStartTransaction(transaction, error); });
    }

    void didCloseFromServer(UniqueIDBDatabaseConnection &connection, const IDBError &error) final {
        callOnMainRunLoop([=, connection = connection.identifier()] {
            client().didCloseFromServer(connection, error);
        });
    }

    void notifyOpenDBRequestBlocked(const IDBResourceIdentifier &request, uint64_t oldVersion,
                                    uint64_t newVersion) final {
        callOnMainRunLoop(
            [=] { client().notifyOpenDBRequestBlocked(request, oldVersion, newVersion); });
    }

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

// Made when a database stores its first Blob (SQLiteIDBTransaction), so that a
// page that stores none writes nothing to /data.
String blobDirectory() {
    auto directory = OriginStorage::temporaryPath();
    return directory.empty() ? String() : String::fromUTF8((directory + "/idb").c_str());
}

// The process's one server and the connections to it, for every page in the
// process (a shared worker's included).
struct Databases {
    Ref<Requests> requests = adoptRef(*new Requests);
    Ref<IDBConnectionToServer> client =
        IDBConnectionToServer::create(requests, PAL::SessionID::defaultSessionID());
    Results results;
    Ref<IDBConnectionToClient> connection = IDBConnectionToClient::create(results);
    // Never refused (see the top): the databases are in memory, not on /data,
    // and what they asked for stays counted after they shrink or go.
    IDBServer::IDBServer server{blobDirectory(), [](const ClientOrigin &origin, uint64_t bytes) {
                                    requested.add(origin, 0).iterator->value += bytes;
                                    return true;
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
} // namespace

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
