#include "config.h"
// Service workers in the page's own process. WebKit keeps their registrations
// and decides what they control in its network process (WebCore's SWServer),
// and runs them in a web process of their own; here each page process has an
// SWServer of its own, and runs its workers on threads of their own, each
// with a page that shows nothing, as web_workers.cpp runs shared workers.
//
// The pages of every process share the registrations: each is a file,
// /data/serviceworkers/<top origin>/<scope>, holding what its newest
// installed worker needs to run again (scope, script URL, policies, routes)
// and its scripts, written whole and renamed into place as the worker
// installs, which the server takes for active when it reads it. A process
// reads an origin's files when one of its pages first looks for a
// registration there, and again, for files it has not seen, whenever a page
// looks again or navigates, so that a worker installed by one page controls
// the next page, in another process. Each process runs its own copy of a
// worker; a registration that another process updates or removes keeps its
// old state here until this process updates it itself.
//
// A navigation, or a worker's script, that falls in a registration's scope
// becomes its active worker's client, and its request goes to the worker as
// a fetch event, as do the requests of the documents and workers it
// controls. What the worker answers reaches the request's loader as the
// network's answer would; what it does not, loads as usual. A navigation's
// preload, and the network's side of a static route's race, load here beside
// the fetch event; a static route to the caches reads them here. A
// registration's notifications are kept here too, for this process's pages
// and workers. Push and background fetch are not offered.
#include "web_serviceworkers.h"
#include "web_browser.h"
#include "web_cachestorage.h"
#include "web_content.h"
#include "web_filesystem.h"
#include "web_notifications.h"
#include "web_storage.h"
#include "web_workers.h"
#include <WebCore/BackgroundFetchInformation.h>
#include <WebCore/BackgroundFetchRecordInformation.h>
#include <WebCore/BackgroundFetchRecordLoader.h>
#include <WebCore/BackgroundFetchRequest.h>
#include <WebCore/BackgroundFetchStore.h>
#include <WebCore/ContentSecurityPolicyResponseHeaders.h>
#include <WebCore/CookieChangeSubscription.h>
#include <WebCore/CrossOriginAccessControl.h>
#include <WebCore/CrossOriginEmbedderPolicy.h>
#include <WebCore/DOMCacheEngine.h>
#include <WebCore/Document.h>
#include <WebCore/DocumentLoader.h>
#include <WebCore/DocumentPage.h>
#include <WebCore/EmptyClients.h>
#include <WebCore/EventLoop.h>
#include <WebCore/FetchLoader.h>
#include <WebCore/FetchLoaderClient.h>
#include <WebCore/FocusController.h>
#include <WebCore/FormData.h>
#include <WebCore/FrameDestructionObserverInlines.h>
#include <WebCore/FrameLoader.h>
#include <WebCore/HTTPHeaderNames.h>
#include <WebCore/LocalFrame.h>
#include <WebCore/LocalFrameInlines.h>
#include <WebCore/MessageWithMessagePorts.h>
#include <WebCore/NavigationScheduler.h>
#include <WebCore/NetworkLoadMetrics.h>
#include <WebCore/NotificationClient.h>
#include <WebCore/NotificationData.h>
#include <WebCore/NotificationEventType.h>
#include <WebCore/NotificationPayload.h>
#include <WebCore/Page.h>
#include <WebCore/PageConfiguration.h>
#include <WebCore/ProcessIdentifier.h>
#include <WebCore/ResourceHandle.h>
#include <WebCore/ResourceHandleClient.h>
#include <WebCore/RetrieveRecordsOptions.h>
#include <WebCore/SWClientConnection.h>
#include <WebCore/SWContextManager.h>
#include <WebCore/SWOriginStore.h>
#include <WebCore/SWRegistrationStore.h>
#include <WebCore/SWServer.h>
#include <WebCore/SWServerDelegate.h>
#include <WebCore/SWServerRegistration.h>
#include <WebCore/SWServerToContextConnection.h>
#include <WebCore/SWServerWorker.h>
#include <WebCore/SecurityOrigin.h>
#include <WebCore/SecurityPolicy.h>
#include <WebCore/ServiceWorkerClientData.h>
#include <WebCore/ServiceWorkerClientPendingMessage.h>
#include <WebCore/ServiceWorkerContextData.h>
#include <WebCore/ServiceWorkerFetch.h>
#include <WebCore/ServiceWorkerJob.h>
#include <WebCore/ServiceWorkerJobData.h>
#include <WebCore/ServiceWorkerProvider.h>
#include <WebCore/ServiceWorkerRoute.h>
#include <WebCore/ServiceWorkerThreadProxy.h>
#include <WebCore/Settings.h>
#include <WebCore/SharedBuffer.h>
#include <WebCore/Site.h>
#include <WebCore/SubresourceLoader.h>
#include <WebCore/TextResourceDecoder.h>
#include <WebCore/WebCorePersistentCoders.h>
#include <WebCore/WorkerFetchResult.h>
#include <WebCore/WorkerScriptLoader.h>
#include <pal/SessionID.h>
#include <pal/text/TextEncoding.h>
#include <wtf/CryptographicallyRandomNumber.h>
#include <wtf/Deque.h>
#include <wtf/HashMap.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/RunLoop.h>
#include <wtf/persistence/PersistentCoders.h>
#include <wtf/persistence/PersistentDecoder.h>
#include <wtf/persistence/PersistentEncoder.h>
#include <wtf/text/StringBuilder.h>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <set>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace SOS2 {

using namespace WebCore;

namespace {

class ClientConnection;
class ServerConnection;
class Store;

// Made by installServiceWorkers, for the process's life.
SWServer *swServer;
// The server's connection for the process's documents and workers: their
// jobs and calls, and what the server tells them (WebKit's
// WebSWServerConnection).
ServerConnection *serverConnection;
ClientConnection *clientConnection;
Store *registrationStore;

// Work that WebKit sends to another process as a message: it runs on a later
// turn of the page's event loop, in the order sent.
void later(Function<void()> &&work) { RunLoop::mainSingleton().dispatch(WTF::move(work)); }

// An answer, given as a message's reply would be: on a later turn.
template <typename Callback, typename... Values>
void answer(Callback &&callback, Values &&...values) {
    later(
        [callback = std::forward<Callback>(callback),
         ... values = std::forward<Values>(values)]() mutable { callback(WTF::move(values)...); });
}

// The registrations' notifications shown and not closed, oldest first, as
// getNotifications() lists them: this process's only.
Vector<NotificationData> &notifications() {
    static NeverDestroyed<Vector<NotificationData>> shown;
    return shown;
}

// The registrations' files (see above).
constexpr const char *registrationRoot = "/data/serviceworkers";

std::string originDirectory(const SecurityOriginData &topOrigin) {
    return std::string(registrationRoot) + '/' + hashedName(utf8(topOrigin.databaseIdentifier()));
}

std::string recordPath(const ServiceWorkerRegistrationKey &key) {
    return originDirectory(key.topOrigin()) + '/' + hashedName(utf8(key.toDatabaseKey()));
}

// The first limit bytes of a file, or all of it if shorter.
std::optional<Vector<uint8_t>> readFile(const std::string &path, size_t limit = SIZE_MAX) {
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) return std::nullopt;
    std::optional<Vector<uint8_t>> result;
    struct stat info;
    if (!fstat(fd, &info) && info.st_size >= 0) {
        Vector<uint8_t> bytes(std::min(size_t(info.st_size), limit));
        if (readAll(fd, bytes.mutableSpan())) result = WTF::move(bytes);
    }
    ::close(fd);
    return result;
}

Vector<uint8_t> scriptBytes(const ScriptBuffer &script) {
    auto *buffer = script.buffer();
    return buffer ? Vector<uint8_t>(buffer->makeContiguous()->span()) : Vector<uint8_t>();
}

// What WebKit's SWRegistrationDatabase is to its network process: the
// server's registrations, stored and read again. A registration's file holds
// a version, its description and then its scripts, each part with a
// checksum; as with WebKit's store, a page reads the scripts only when the
// worker first runs (retrieveWorkerScripts).
class Store final : public SWRegistrationStore {
public:
    // The registrations of an origin already read that other processes have
    // stored since: the server gets those it does not have.
    void refresh(const SecurityOriginData &topOrigin) {
        if (topOrigin.isNull() || topOrigin.isOpaque() ||
            !swServer->isImportCompletedForOrigin(topOrigin))
            return;
        for (auto &path : paths(topOrigin)) {
            if (seen.contains(path)) continue;
            auto data = read(path, topOrigin);
            if (!data) continue;
            if (swServer->getRegistration(data->registration.key))
                versions.remove(data->serviceWorkerIdentifier);
            else swServer->addRegistrationFromStore(WTF::move(*data), [] { });
        }
    }

private:
    void clearAll(CompletionHandler<void()> &&done) final { done(); }

    void flushChanges(CompletionHandler<void()> &&done) final { done(); }

    void closeFiles(CompletionHandler<void()> &&done) final { done(); }

    // Never answered: given the origins that have registrations, the server
    // would look for none of an origin that another process registers later.
    void importOriginList(
        CompletionHandler<void(std::optional<HashSet<ClientOrigin>> &&)> &&done) final {
        originList = WTF::move(done);
    }

    void importRegistrationsForOrigin(
        const SecurityOriginData &topOrigin,
        CompletionHandler<void(std::optional<Vector<ServiceWorkerContextData>> &&)> &&done) final {
        Vector<ServiceWorkerContextData> result;
        for (auto &path : paths(topOrigin))
            if (auto data = read(path, topOrigin)) result.append(WTF::move(*data));
        done(WTF::move(result));
    }

    void updateRegistration(const ServiceWorkerContextData &data) final {
        auto &key = data.registration.key;
        auto path = recordPath(key);
        // A worker read from its file whose scripts this process has not read
        // yet (a navigation preload change) keeps those of the file, or, if
        // another process replaced or removed it, leaves it as it is.
        std::optional<ServiceWorkerScripts> kept;
        if (auto known = versions.getOptional(data.serviceWorkerIdentifier)) {
            uint64_t version = 0;
            ServiceWorkerScripts scripts{data.serviceWorkerIdentifier, {}, {}};
            auto bytes = readFile(path);
            if (!bytes || !decode(*bytes, key.topOrigin(), version, &scripts) || version != *known)
                return;
            kept = WTF::move(scripts);
        }
        seen.insert(path);
        ::mkdir(registrationRoot, 0700);
        ::mkdir(originDirectory(key.topOrigin()).c_str(), 0700);
        auto version = cryptographicallyRandomNumber<uint64_t>();
        WTF::Persistence::Encoder encoder;
        encoder << version << key.toDatabaseKey()
                << data.registration.scopeURL << data.registration.lastUpdateTime
                << uint8_t(data.registration.updateViaCache) << data.scriptURL
                << uint8_t(data.workerType) << data.contentSecurityPolicy
                << data.crossOriginEmbedderPolicy << data.referrerPolicy
                << data.navigationPreloadState << data.routes
                << uint64_t(data.scriptResourceMap.size());
        for (auto &[url, imported] : data.scriptResourceMap)
            encoder << url << imported.responseURL << imported.mimeType;
        encoder.encodeChecksum();
        encoder << scriptBytes(kept ? kept->mainScript : data.script);
        for (auto &[url, imported] : data.scriptResourceMap)
            encoder << scriptBytes(kept ? kept->importedScripts.get(url) : imported.script);
        encoder.encodeChecksum();
        struct stat existing{};
        int64_t oldSize = !stat(path.c_str(), &existing) ? existing.st_size : 0;
        int64_t delta = int64_t(encoder.span().size()) - oldSize;
        if (delta > 0 &&
            !OriginStorage::allowBytes(OriginStorage::directoryBytes(originDirectory(key.topOrigin())),
                                       delta))
            return;
        replaceFile(path, encoder.span());
        if (kept) versions.set(data.serviceWorkerIdentifier, version);
    }

    void removeRegistration(const ServiceWorkerRegistrationKey &key) final {
        notifications().removeAllMatching(
            [&](auto &shown) { return shown.serviceWorkerRegistrationURL == key.scope(); });
        auto path = recordPath(key);
        seen.erase(path);
        ::unlink(path.c_str());
        // Gone once it holds no registration.
        ::rmdir(originDirectory(key.topOrigin()).c_str());
    }

    void retrieveWorkerScripts(
        ServiceWorkerIdentifier worker, const ServiceWorkerRegistrationKey &key, const URL &,
        const Vector<URL> &,
        CompletionHandler<void(std::optional<ServiceWorkerScripts> &&)> &&done) final {
        auto known = versions.take(worker);
        auto bytes = readFile(recordPath(key));
        uint64_t version = 0;
        ServiceWorkerScripts scripts{worker, {}, {}};
        // Removed by another process: the server removes it here too.
        if (!bytes || !decode(*bytes, key.topOrigin(), version, &scripts))
            return done(std::nullopt);
        // Another process stored a new worker since this one read the
        // registration: this worker does nothing until the registration's next
        // update check, which finds the script changed.
        if (version != known) scripts = {worker, ScriptBuffer(SharedBuffer::create()), {}};
        done(WTF::move(scripts));
    }

    std::vector<std::string> paths(const SecurityOriginData &topOrigin) {
        std::vector<std::string> result;
        auto directory = originDirectory(topOrigin);
        if (DIR *dir = opendir(directory.c_str())) {
            // Not ".", "..", nor a file being written.
            while (auto *entry = readdir(dir))
                if (!strchr(entry->d_name, '.')) result.push_back(directory + '/' + entry->d_name);
            closedir(dir);
        }
        return result;
    }

    // A registration's file, as the server takes it from a store: its worker
    // activated, with identifiers of this process's, and its scripts to be
    // read when it first runs.
    std::optional<ServiceWorkerContextData> read(const std::string &path,
                                                 const SecurityOriginData &topOrigin) {
        seen.insert(path);
        // A description fits the first read unless it is long.
        constexpr size_t first = 16 * 1024;
        uint64_t version = 0;
        auto bytes = readFile(path, first);
        auto data = bytes ? decode(*bytes, topOrigin, version) : std::nullopt;
        if (!data && bytes && bytes->size() == first && (bytes = readFile(path)))
            data = decode(*bytes, topOrigin, version);
        if (data) versions.set(data->serviceWorkerIdentifier, version);
        return data;
    }

    // A registration's file, its scripts read into scripts if given.
    static std::optional<ServiceWorkerContextData> decode(std::span<const uint8_t> bytes,
                                                          const SecurityOriginData &topOrigin,
                                                          uint64_t &version,
                                                          ServiceWorkerScripts *scripts = nullptr) {
        WTF::Persistence::Decoder decoder(bytes);
        String keyString, referrerPolicy;
        URL scopeURL, scriptURL;
        WallTime lastUpdateTime;
        uint8_t updateViaCache = 0, workerType = 0;
        ContentSecurityPolicyResponseHeaders contentSecurityPolicy;
        CrossOriginEmbedderPolicy crossOriginEmbedderPolicy;
        NavigationPreloadState navigationPreloadState;
        Vector<ServiceWorkerRoute> routes;
        uint64_t count = 0;
        if (!next(decoder, version) || !next(decoder, keyString) || !next(decoder, scopeURL) ||
            !next(decoder, lastUpdateTime) || !next(decoder, updateViaCache) ||
            !next(decoder, scriptURL) || !next(decoder, workerType) ||
            !next(decoder, contentSecurityPolicy) || !next(decoder, crossOriginEmbedderPolicy) ||
            !next(decoder, referrerPolicy) || !next(decoder, navigationPreloadState) ||
            !next(decoder, routes) || !next(decoder, count))
            return std::nullopt;
        auto key = ServiceWorkerRegistrationKey::fromDatabaseKey(keyString);
        if (!key || key->topOrigin() != topOrigin ||
            updateViaCache > uint8_t(ServiceWorkerUpdateViaCache::None) ||
            workerType > uint8_t(WorkerType::Module))
            return std::nullopt;
        Vector<URL> urls;
        MemoryCompactRobinHoodHashMap<URL, ServiceWorkerImportedScript> imported;
        for (uint64_t i = 0; i < count; ++i) {
            URL url, responseURL;
            String mimeType;
            if (!next(decoder, url) || !next(decoder, responseURL) || !next(decoder, mimeType))
                return std::nullopt;
            urls.append(url);
            imported.add(WTF::move(url),
                         ServiceWorkerImportedScript{ScriptBuffer(), WTF::move(responseURL),
                                                     WTF::move(mimeType)});
        }
        if (!decoder.verifyChecksum()) return std::nullopt;
        if (scripts) {
            Vector<uint8_t> script;
            if (!next(decoder, script)) return std::nullopt;
            scripts->mainScript = ScriptBuffer(SharedBuffer::create(WTF::move(script)));
            for (auto &url : urls) {
                if (!next(decoder, script)) return std::nullopt;
                scripts->importedScripts.add(url,
                                             ScriptBuffer(SharedBuffer::create(WTF::move(script))));
            }
            if (!decoder.verifyChecksum()) return std::nullopt;
        }
        auto worker = ServiceWorkerIdentifier::generate();
        auto registration = ServiceWorkerRegistrationIdentifier::generate();
        auto type = static_cast<WorkerType>(workerType);
        ServiceWorkerData data{worker, registration, scriptURL, ServiceWorkerState::Activated,
                               type};
        ServiceWorkerRegistrationData registrationData{
            *key,           registration,
            scopeURL,       static_cast<ServiceWorkerUpdateViaCache>(updateViaCache),
            lastUpdateTime, std::nullopt,
            std::nullopt,   data};
        // Scripts come only over HTTPS, or from localhost.
        CertificateInfo certificate(scriptURL.protocolIs("https"_s));
        return ServiceWorkerContextData{std::nullopt,
                                        WTF::move(registrationData),
                                        worker,
                                        ScriptBuffer(),
                                        certificate,
                                        WTF::move(contentSecurityPolicy),
                                        WTF::move(crossOriginEmbedderPolicy),
                                        WTF::move(referrerPolicy),
                                        WTF::move(scriptURL),
                                        type,
                                        true,
                                        LastNavigationWasAppInitiated::Yes,
                                        WTF::move(imported),
                                        std::nullopt,
                                        WTF::move(navigationPreloadState),
                                        WTF::move(routes)};
    }

    CompletionHandler<void(std::optional<HashSet<ClientOrigin>> &&)> originList;
    // The files this process has read, stored or removed.
    std::set<std::string> seen;
    // The version of its file that each worker read from one came from.
    HashMap<ServiceWorkerIdentifier, uint64_t> versions;
};

// The origins that have registrations, which WebKit keeps for its website
// data API: nothing asks here.
class OriginStore final : public SWOriginStore {
    void importComplete() final { }

    void addToStore(const SecurityOriginData &) final { }

    void removeFromStore(const SecurityOriginData &) final { }

    void clearStore() final { }
};

// Background fetch is not offered; the server still wants a store for it.
class BackgroundFetches final : public BackgroundFetchStore {
    void initializeFetches(const ServiceWorkerRegistrationKey &,
                           CompletionHandler<void()> &&done) final {
        done();
    }

    void clearFetch(const ServiceWorkerRegistrationKey &, const String &,
                    CompletionHandler<void()> &&done) final {
        done();
    }

    void clearAllFetches(const ServiceWorkerRegistrationKey &,
                         CompletionHandler<void()> &&done) final {
        done();
    }

    void storeFetch(const ServiceWorkerRegistrationKey &, const String &, uint64_t, uint64_t,
                    std::optional<size_t>, Vector<uint8_t> &&,
                    CompletionHandler<void(StoreResult)> &&done) final {
        done(StoreResult::InternalError);
    }

    void storeFetchResponseBodyChunk(const ServiceWorkerRegistrationKey &, const String &, size_t,
                                     const SharedBuffer &,
                                     CompletionHandler<void(StoreResult)> &&done) final {
        done(StoreResult::InternalError);
    }

    void retrieveResponseBody(const ServiceWorkerRegistrationKey &, const String &, size_t,
                              RetrieveRecordResponseBodyCallback &&done) final {
        done(makeUnexpected(ResourceError{ResourceError::Type::General}));
    }
};

// A soft update's fetch of a worker's script, or of one it imports, as
// WebKit's ServiceWorkerSoftUpdateLoader makes it in its network process: no
// redirects, the response checked as a service worker script's, the body
// decoded as text. The browser's own website's scripts come from its files.
class ScriptLoader final : public ResourceHandleClient {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(ScriptLoader);

public:
    static void start(ServiceWorkerJobData &&job, bool refresh, ResourceRequest &&request,
                      CompletionHandler<void(WorkerFetchResult &&)> &&done) {
        auto *loader = new ScriptLoader(WTF::move(job), WTF::move(done));
        request.setCachePolicy(refresh ? ResourceRequestCachePolicy::RefreshAnyCacheData
                                       : ResourceRequestCachePolicy::UseProtocolCachePolicy);
        if (isLocalURL(request.url())) {
            later([loader, request = WTF::move(request)] {
                ResourceResponse response;
                Vector<uint8_t> bytes;
                auto error = readLocalResource(request, response, bytes);
                if (error.isNull()) error = loader->check(response);
                if (!error.isNull()) return loader->fail(error);
                loader->append(bytes.span());
                loader->complete();
            });
            return;
        }
        loader->handle = ResourceHandle::create(
            nullptr, request, loader, false, false, ContentEncodingSniffingPolicy::Default,
            SecurityOrigin::create(loader->job.scriptURL), false);
        if (!loader->handle) loader->fail(ResourceError{ResourceError::Type::General});
    }

private:
    ScriptLoader(ServiceWorkerJobData &&job, CompletionHandler<void(WorkerFetchResult &&)> &&done)
        : job(WTF::move(job)), done(WTF::move(done)) { }

    void willSendRequestAsync(ResourceHandle *, ResourceRequest &&, ResourceResponse &&,
                              CompletionHandler<void(ResourceRequest &&)> &&next) final {
        next({});
        fail(ResourceError{ResourceError::Type::Cancellation});
    }

    void didReceiveResponseAsync(ResourceHandle *, ResourceResponse &&response,
                                 CompletionHandler<void()> &&next) final {
        auto error = check(response);
        next();
        if (!error.isNull()) fail(error);
    }

    void didReceiveBuffer(ResourceHandle *, const FragmentedSharedBuffer &buffer, int) final {
        buffer.forEachSegment([&](std::span<const uint8_t> segment) { append(segment); });
    }

    void didFinishLoading(ResourceHandle *, const NetworkLoadMetrics &) final { complete(); }

    void didFail(ResourceHandle *, const ResourceError &error) final { fail(error); }

    void wasBlocked(ResourceHandle *) final {
        fail(ResourceError{ResourceError::Type::AccessControl});
    }

    void cannotShowURL(ResourceHandle *) final {
        fail(ResourceError{ResourceError::Type::General});
    }

    // ServiceWorkerSoftUpdateLoader::processResponse.
    ResourceError check(const ResourceResponse &response) {
        auto source = job.workerType == WorkerType::Module
                          ? WorkerScriptLoader::Source::ModuleScript
                          : WorkerScriptLoader::Source::ClassicWorkerScript;
        auto error = WorkerScriptLoader::validateWorkerResponse(
            response, source, FetchOptions::Destination::Serviceworker);
        if (error.isNull()) error = ServiceWorkerJob::validateServiceWorkerResponse(job, response);
        if (!error.isNull()) return error;
        certificate = response.certificateInfo().value_or(CertificateInfo{});
        contentSecurityPolicy = ContentSecurityPolicyResponseHeaders{response};
        crossOriginEmbedderPolicy = obtainCrossOriginEmbedderPolicy(response, nullptr);
        referrerPolicy = response.httpHeaderField(HTTPHeaderName::ReferrerPolicy);
        String encoding = response.textEncodingName();
        decoder = TextResourceDecoder::create(
            "text/javascript"_s, PAL::TextEncoding{encoding.isEmpty() ? "UTF-8"_s : encoding});
        return {};
    }

    void append(std::span<const uint8_t> bytes) {
        if (decoder && !bytes.empty()) script.append(decoder->decode(bytes));
    }

    void complete() {
        if (!decoder) return fail(ResourceError{ResourceError::Type::General});
        script.append(decoder->flush());
        finish({ScriptBuffer{script.toString()},
                job.scriptURL,
                certificate,
                contentSecurityPolicy,
                crossOriginEmbedderPolicy,
                referrerPolicy,
                {}});
    }

    void fail(const ResourceError &error) { finish(workerFetchError(error)); }

    // Once; the loader goes on the event loop's next turn: the handle may be
    // calling it.
    void finish(WorkerFetchResult &&result) {
        if (!done) return;
        if (handle) handle->cancel();
        std::exchange(done, nullptr)(WTF::move(result));
        later([this] { delete this; });
    }

    ServiceWorkerJobData job;
    CompletionHandler<void(WorkerFetchResult &&)> done;
    RefPtr<ResourceHandle> handle;
    RefPtr<TextResourceDecoder> decoder;
    StringBuilder script;
    CertificateInfo certificate;
    ContentSecurityPolicyResponseHeaders contentSecurityPolicy;
    CrossOriginEmbedderPolicy crossOriginEmbedderPolicy;
    String referrerPolicy;
};

HashMap<ScriptExecutionContextIdentifier, ClientOrigin> &clientOrigins() {
    static NeverDestroyed<HashMap<ScriptExecutionContextIdentifier, ClientOrigin>> origins;
    return origins;
}

// A WindowClient.navigate() whose navigation started: it is answered when the
// frame's next document registers (registerClient).
struct Navigation {
    WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(Navigation);

    ScriptExecutionContextIdentifier client;
    ServiceWorkerIdentifier worker;
    SWContextManager::Connection::NavigateCallback done;
};

HashMap<FrameIdentifier, std::unique_ptr<Navigation>> &navigations() {
    static NeverDestroyed<HashMap<FrameIdentifier, std::unique_ptr<Navigation>>> pending;
    return pending;
}

// As WebKit's WebSWServerConnection::registerServiceWorkerClientInternal: a
// document or worker, or one about to be (creating).
void registerClient(ClientOrigin &&origin, ServiceWorkerClientData &&data,
                    std::optional<ServiceWorkerRegistrationIdentifier> controller,
                    String &&userAgent, SWServer::IsBeingCreatedClient creating);

void unregisterClient(ScriptExecutionContextIdentifier client) {
    if (auto origin = clientOrigins().takeOptional(client))
        swServer->unregisterServiceWorkerClient(*origin, client);
}

// Clients.get(...).focus(), as WebKit's WebSWServerConnection::focusServiceWorkerClient
// and its UI process do it, without bringing the page into view.
void focusClient(ScriptExecutionContextIdentifier client,
                 CompletionHandler<void(std::optional<ServiceWorkerClientData> &&)> &&done) {
    auto focus = [done = WTF::move(done)](Document *document) mutable {
        if (!document) return done(std::nullopt);
        document->eventLoop().queueTask(
            TaskSource::Networking, [document = Ref{*document}, done = WTF::move(done)]() mutable {
                RefPtr frame = document->frame();
                RefPtr page = document->page();
                if (!frame || !page) return done(std::nullopt);
                page->focusController().setFocusedFrame(frame.get());
                done(ServiceWorkerClientData::from(document));
            });
    };
    if (RefPtr document = Document::allDocumentsMap().get(client)) return focus(document.get());
    if (auto *loader = DocumentLoader::fromScriptExecutionContextIdentifier(client))
        return loader->whenDocumentIsCreated(WTF::move(focus));
    focus(nullptr);
}

// The process's documents and workers, connected to the server as WebKit's
// WebSWClientConnection connects a web process to its network process: what
// they ask reaches the server on a later turn, in order.
class ClientConnection final : public SWClientConnection {
public:
    static Ref<ClientConnection> create() { return adoptRef(*new ClientConnection); }

    // For the server's connections, which pass on what it tells the clients.
    using SWClientConnection::fireUpdateFoundEvent;
    using SWClientConnection::jobRejectedInServer;
    using SWClientConnection::notifyClientsOfControllerChange;
    using SWClientConnection::postMessageToServiceWorkerClient;
    using SWClientConnection::registrationJobResolvedInServer;
    using SWClientConnection::setRegistrationLastUpdateTime;
    using SWClientConnection::setRegistrationUpdateViaCache;
    using SWClientConnection::startScriptFetchForServer;
    using SWClientConnection::updateBackgroundFetchRegistration;
    using SWClientConnection::updateRegistrationState;
    using SWClientConnection::updateWorkerState;

private:
    void matchRegistration(SecurityOriginData &&topOrigin, const URL &,
                           RegistrationCallback &&) final;
    void getRegistrations(SecurityOriginData &&topOrigin, const URL &,
                          GetRegistrationsCallback &&) final;
    void whenRegistrationReady(const SecurityOriginData &topOrigin, const URL &,
                               WhenRegistrationReadyCallback &&) final;
    void addServiceWorkerRegistrationInServer(ServiceWorkerRegistrationIdentifier) final;
    void removeServiceWorkerRegistrationInServer(ServiceWorkerRegistrationIdentifier) final;
    void scheduleUnregisterJobInServer(ServiceWorkerRegistrationIdentifier,
                                       ServiceWorkerOrClientIdentifier,
                                       CompletionHandler<void(ExceptionOr<bool> &&)> &&) final;
    void registerServiceWorkerInServer(ServiceWorkerIdentifier) final;
    void unregisterServiceWorkerInServer(ServiceWorkerIdentifier) final;
    void didResolveRegistrationPromise(const ServiceWorkerRegistrationKey &) final;
    void postMessageToServiceWorker(ServiceWorkerIdentifier destination, MessageWithMessagePorts &&,
                                    const ServiceWorkerOrClientIdentifier &source) final;
    SWServerConnectionIdentifier serverConnectionIdentifier() const final;

    bool mayHaveServiceWorkerRegisteredForOrigin(const SecurityOriginData &) const final {
        return true;
    }

    void registerServiceWorkerClient(
        const ClientOrigin &origin, ServiceWorkerClientData &&data,
        const std::optional<ServiceWorkerRegistrationIdentifier> &controller,
        String &&userAgent) final {
        later([origin, data = WTF::move(data), controller,
               userAgent = WTF::move(userAgent)]() mutable {
            registerClient(ClientOrigin{origin}, WTF::move(data), controller, WTF::move(userAgent),
                           SWServer::IsBeingCreatedClient::No);
        });
    }

    void unregisterServiceWorkerClient(ScriptExecutionContextIdentifier client) final {
        later([client] { unregisterClient(client); });
    }

    void finishFetchingScriptInServer(const ServiceWorkerJobDataIdentifier &,
                                      ServiceWorkerRegistrationKey &&, WorkerFetchResult &&) final;
    void scheduleJobInServer(const ServiceWorkerJobData &) final;

    // Push is not offered.
    void subscribeToPushService(ServiceWorkerRegistrationIdentifier, const Vector<uint8_t> &,
                                SubscribeToPushServiceCallback &&done) final {
        answer(WTF::move(done),
               Exception{ExceptionCode::NotAllowedError, "Push is not available"_s});
    }

    void unsubscribeFromPushService(ServiceWorkerRegistrationIdentifier, PushSubscriptionIdentifier,
                                    UnsubscribeFromPushServiceCallback &&done) final {
        answer(WTF::move(done), false);
    }

    void getPushSubscription(ServiceWorkerRegistrationIdentifier,
                             GetPushSubscriptionCallback &&done) final {
        answer(WTF::move(done), std::optional<PushSubscriptionData>{});
    }

    void getPushPermissionState(ServiceWorkerRegistrationIdentifier,
                                GetPushPermissionStateCallback &&done) final {
        answer(WTF::move(done), PushPermissionState::Denied);
    }

#if ENABLE(NOTIFICATION_EVENT)
    void getNotifications(const URL &scope, const String &tag,
                          GetNotificationsCallback &&done) final {
        Vector<NotificationData> found;
        for (auto &shown : notifications())
            if (shown.serviceWorkerRegistrationURL == scope && (tag.isEmpty() || shown.tag == tag))
                found.append(shown);
        answer(WTF::move(done), WTF::move(found));
    }
#endif

    // Navigation preload's state, which the registration's file keeps
    // (updateRegistration); answered as WebKit's network process does.
    static ExceptionOr<void> preloadResult(std::optional<ExceptionData> &&error) {
        if (error) return error->toException();
        return {};
    }

    static void
    changePreload(ServiceWorkerRegistrationIdentifier registration, ExceptionOrVoidCallback &&done,
                  Function<std::optional<ExceptionData>(SWServerRegistration &)> &&change) {
        later([registration, done = WTF::move(done), change = WTF::move(change)]() mutable {
            RefPtr serverRegistration = swServer->getRegistration(registration);
            if (!serverRegistration)
                return done(Exception{ExceptionCode::InvalidStateError, "No registration"_s});
            done(preloadResult(change(*serverRegistration)));
        });
    }

    void enableNavigationPreload(ServiceWorkerRegistrationIdentifier registration,
                                 ExceptionOrVoidCallback &&done) final {
        changePreload(registration, WTF::move(done),
                      [](auto &registration) { return registration.enableNavigationPreload(); });
    }

    void disableNavigationPreload(ServiceWorkerRegistrationIdentifier registration,
                                  ExceptionOrVoidCallback &&done) final {
        changePreload(registration, WTF::move(done),
                      [](auto &registration) { return registration.disableNavigationPreload(); });
    }

    void setNavigationPreloadHeaderValue(ServiceWorkerRegistrationIdentifier registration,
                                         String &&value, ExceptionOrVoidCallback &&done) final {
        changePreload(registration, WTF::move(done),
                      [value = WTF::move(value)](auto &registration) mutable {
                          return registration.setNavigationPreloadHeaderValue(WTF::move(value));
                      });
    }

    void getNavigationPreloadState(ServiceWorkerRegistrationIdentifier registration,
                                   ExceptionOrNavigationPreloadStateCallback &&done) final {
        later([registration, done = WTF::move(done)]() mutable {
            RefPtr serverRegistration = swServer->getRegistration(registration);
            if (!serverRegistration)
                return done(Exception{ExceptionCode::InvalidStateError, "No registration"_s});
            done(NavigationPreloadState{serverRegistration->navigationPreloadState()});
        });
    }

    // Background fetch is not offered.
    void startBackgroundFetch(ServiceWorkerRegistrationIdentifier, const String &,
                              Vector<BackgroundFetchRequest> &&, BackgroundFetchOptions &&,
                              ExceptionOrBackgroundFetchInformationCallback &&done) final {
        answer(WTF::move(done),
               Exception{ExceptionCode::NotSupportedError, "Background fetch is not available"_s});
    }

    void backgroundFetchInformation(ServiceWorkerRegistrationIdentifier, const String &,
                                    ExceptionOrBackgroundFetchInformationCallback &&done) final {
        answer(WTF::move(done), std::optional<BackgroundFetchInformation>{});
    }

    void backgroundFetchIdentifiers(ServiceWorkerRegistrationIdentifier,
                                    BackgroundFetchIdentifiersCallback &&done) final {
        answer(WTF::move(done), Vector<String>{});
    }

    void abortBackgroundFetch(ServiceWorkerRegistrationIdentifier, const String &,
                              AbortBackgroundFetchCallback &&done) final {
        answer(WTF::move(done), false);
    }

    void matchBackgroundFetch(ServiceWorkerRegistrationIdentifier, const String &,
                              RetrieveRecordsOptions &&,
                              MatchBackgroundFetchCallback &&done) final {
        answer(WTF::move(done), Vector<BackgroundFetchRecordInformation>{});
    }

    void retrieveRecordResponse(BackgroundFetchRecordIdentifier,
                                RetrieveRecordResponseCallback &&done) final {
        answer(WTF::move(done), Exception{ExceptionCode::NotSupportedError});
    }

    void retrieveRecordResponseBody(BackgroundFetchRecordIdentifier,
                                    RetrieveRecordResponseBodyCallback &&done) final {
        later([done = WTF::move(done)] {
            done(makeUnexpected(ResourceError{ResourceError::Type::General}));
        });
    }

    // As WebKit's network process keeps them: on the registration.
    void addCookieChangeSubscriptions(ServiceWorkerRegistrationIdentifier registration,
                                      Vector<CookieChangeSubscription> &&subscriptions,
                                      ExceptionOrVoidCallback &&done) final {
        later([registration, subscriptions = WTF::move(subscriptions),
               done = WTF::move(done)]() mutable {
            if (RefPtr serverRegistration = swServer->getRegistration(registration))
                serverRegistration->addCookieChangeSubscriptions(WTF::move(subscriptions));
            done({});
        });
    }

    void removeCookieChangeSubscriptions(ServiceWorkerRegistrationIdentifier registration,
                                         Vector<CookieChangeSubscription> &&subscriptions,
                                         ExceptionOrVoidCallback &&done) final {
        later([registration, subscriptions = WTF::move(subscriptions),
               done = WTF::move(done)]() mutable {
            if (RefPtr serverRegistration = swServer->getRegistration(registration))
                serverRegistration->removeCookieChangeSubscriptions(WTF::move(subscriptions));
            done({});
        });
    }

    void cookieChangeSubscriptions(ServiceWorkerRegistrationIdentifier registration,
                                   ExceptionOrCookieChangeSubscriptionsCallback &&done) final {
        later([registration, done = WTF::move(done)]() mutable {
            RefPtr serverRegistration = swServer->getRegistration(registration);
            done(serverRegistration ? serverRegistration->cookieChangeSubscriptions()
                                    : Vector<CookieChangeSubscription>{});
        });
    }

    // The server checks them at once.
    Ref<AddRoutePromise> addRoutes(ServiceWorkerRegistrationIdentifier registration,
                                   Vector<ServiceWorkerRoute> &&routes) final {
        Expected<void, ExceptionData> result;
        swServer->addRoutes(
            registration, WTF::move(routes),
            [&](Expected<void, ExceptionData> &&value) { result = WTF::move(value); });
        return AddRoutePromise::createAndSettle(WTF::move(result));
    }
};

// The server's connection for the clients (WebKit's WebSWServerConnection),
// twice: one takes the jobs and calls of the process's documents and
// workers; the other bears the process's identifier, which WebCore's client
// identifiers carry, so that the server reaches it about the clients a
// registration controls, and with the soft updates it starts itself.
class ServerConnection final : public SWServer::Connection {
public:
    static Ref<ServerConnection> create(SWServer &server, Identifier identifier) {
        return adoptRef(*new ServerConnection(server, identifier));
    }

    using Connection::addServiceWorkerRegistrationInServer;
    using Connection::finishFetchingScriptInServer;
    using Connection::registerServiceWorkerInServer;
    using Connection::removeServiceWorkerRegistrationInServer;
    using Connection::unregisterServiceWorkerInServer;
    using Connection::whenRegistrationReady;

    // The answers to unregister jobs, by job.
    HashMap<ServiceWorkerJobIdentifier, CompletionHandler<void(ExceptionOr<bool> &&)>> unregisters;

private:
    ServerConnection(SWServer &server, Identifier identifier) : Connection(server, identifier) { }

    bool forClients() const { return this == serverConnection; }

    // What changes reaches the documents' and workers' objects, and, as
    // WebKit's network process also tells a context process, the workers'
    // own registrations.
    void updateRegistrationStateInClient(ServiceWorkerRegistrationIdentifier registration,
                                         ServiceWorkerRegistrationState state,
                                         const std::optional<ServiceWorkerData> &worker) final {
        clientConnection->updateRegistrationState(registration, state, worker);
        SWContextManager::singleton().updateRegistrationState(registration, state, worker);
    }

    void updateWorkerStateInClient(ServiceWorkerIdentifier worker, ServiceWorkerState state) final {
        clientConnection->updateWorkerState(worker, state);
        SWContextManager::singleton().updateWorkerState(worker, state);
    }

    void fireUpdateFoundEvent(ServiceWorkerRegistrationIdentifier registration) final {
        clientConnection->fireUpdateFoundEvent(registration);
        SWContextManager::singleton().fireUpdateFoundEvent(registration);
    }

    void setRegistrationLastUpdateTime(ServiceWorkerRegistrationIdentifier registration,
                                       WallTime time) final {
        clientConnection->setRegistrationLastUpdateTime(registration, time);
        SWContextManager::singleton().setRegistrationLastUpdateTime(registration, time);
    }

    void setRegistrationUpdateViaCache(ServiceWorkerRegistrationIdentifier registration,
                                       ServiceWorkerUpdateViaCache mode) final {
        clientConnection->setRegistrationUpdateViaCache(registration, mode);
        SWContextManager::singleton().setRegistrationUpdateViaCache(registration, mode);
    }

    void notifyClientsOfControllerChange(const HashSet<ScriptExecutionContextIdentifier> &clients,
                                         const std::optional<ServiceWorkerData> &controller) final {
        clientConnection->notifyClientsOfControllerChange(
            clients, std::optional<ServiceWorkerData>{controller});
    }

    void postMessageToServiceWorkerClient(ScriptExecutionContextIdentifier client,
                                          const MessageWithMessagePorts &message,
                                          ServiceWorkerIdentifier source,
                                          const SecurityOriginData &origin) final {
        if (RefPtr worker = swServer->workerByID(source))
            clientConnection->postMessageToServiceWorkerClient(
                client, MessageWithMessagePorts{message}, ServiceWorkerData{worker->data()},
                origin);
    }

    void focusServiceWorkerClient(
        ScriptExecutionContextIdentifier client,
        CompletionHandler<void(std::optional<ServiceWorkerClientData> &&)> &&done) final {
        focusClient(client, WTF::move(done));
    }

    void updateBackgroundFetchRegistration(const BackgroundFetchInformation &information) final {
        clientConnection->updateBackgroundFetchRegistration(information);
    }

    void contextConnectionCreated(SWServerToContextConnection &) final { }

    void rejectJobInClient(ServiceWorkerJobIdentifier job, const ExceptionData &error) final {
        if (auto done = unregisters.take(job)) return done(error.toException());
        if (forClients()) clientConnection->jobRejectedInServer(job, ExceptionData{error});
    }

    void resolveRegistrationJobInClient(ServiceWorkerJobIdentifier job,
                                        const ServiceWorkerRegistrationData &data,
                                        ShouldNotifyWhenResolved notify) final {
        if (forClients())
            clientConnection->registrationJobResolvedInServer(
                job, ServiceWorkerRegistrationData{data}, notify);
        // A soft update's, as SWServer::resolveRegistrationJob does it without
        // this connection.
        else if (notify == ShouldNotifyWhenResolved::Yes) didResolveRegistrationPromise(data.key);
    }

    void resolveUnregistrationJobInClient(ServiceWorkerJobIdentifier job,
                                          const ServiceWorkerRegistrationKey &, bool result) final {
        if (auto done = unregisters.take(job)) done(result);
    }

    void startScriptFetchInClient(ServiceWorkerJobIdentifier job,
                                  const ServiceWorkerRegistrationKey &key,
                                  FetchOptions::Cache cache) final;
};

// A soft update (SWServer::softUpdate), whose script SWServer::startScriptFetch
// would fetch itself if this connection were not there; the same request.
void ServerConnection::startScriptFetchInClient(ServiceWorkerJobIdentifier job,
                                                const ServiceWorkerRegistrationKey &key,
                                                FetchOptions::Cache cache) {
    if (forClients())
        return clientConnection->startScriptFetchForServer(job, ServiceWorkerRegistrationKey{key},
                                                           cache);
    RefPtr registration = swServer->getRegistration(key);
    RefPtr newest = registration ? registration->getNewestWorker() : nullptr;
    if (!newest)
        return finishFetchingScriptInServer(
            {identifier(), job}, key,
            workerFetchError(ResourceError{ResourceError::Type::Cancellation}));
    ServiceWorkerJobData data({identifier(), job}, ServiceWorkerIdentifier::generate());
    data.scriptURL = registration->scriptURL();
    data.topOrigin = key.topOrigin();
    data.scopeURL = registration->scopeURLWithoutFragment();
    data.workerType = newest->type();
    data.type = ServiceWorkerJobType::Update;
    // SWServer::createScriptRequest.
    ResourceRequest request{URL{data.scriptURL}};
    auto topOrigin = data.topOrigin.securityOrigin();
    auto origin = SecurityOrigin::create(data.scriptURL);
    request.setShouldBlockThirdPartyStorage(data.shouldBlockThirdPartyStorage);
    request.setAllowCookies(true);
    request.setFirstPartyForCookies(topOrigin->toURL());
    request.setHTTPHeaderField(HTTPHeaderName::Origin, origin->toString());
    request.setHTTPReferrer(SecurityPolicy::referrerToOriginString(data.scriptURL));
    request.setHTTPUserAgent(
        swServer->serviceWorkerClientUserAgent(ClientOrigin{data.topOrigin, origin->data()}));
    request.setPriority(ResourceLoadPriority::Low);
    request.setIsAppInitiated(registration->isAppInitiated());
    request.setHTTPHeaderField(HTTPHeaderName::ServiceWorker, "script"_s);
    ScriptLoader::start(WTF::move(data), cache == FetchOptions::Cache::NoCache, WTF::move(request),
                        [connection = Ref{*this}, job, key](WorkerFetchResult &&result) {
                            connection->finishFetchingScriptInServer(
                                {connection->identifier(), job}, key, WTF::move(result));
                        });
}

void registerClient(ClientOrigin &&origin, ServiceWorkerClientData &&data,
                    std::optional<ServiceWorkerRegistrationIdentifier> controller,
                    String &&userAgent, SWServer::IsBeingCreatedClient creating) {
    // A sandboxed document is no client.
    if (data.url.protocolIsInHTTPFamily() &&
        origin.clientOrigin != SecurityOriginData::fromURLWithoutStrictOpaqueness(data.url))
        return;
    if (origin.clientOrigin.isNull()) return;
    clientOrigins().set(data.identifier, origin);
    if (creating == SWServer::IsBeingCreatedClient::No) {
        for (auto &pending : swServer->releaseServiceWorkerClientPendingMessage(data.identifier))
            clientConnection->postMessageToServiceWorkerClient(
                data.identifier, WTF::move(pending.message), WTF::move(pending.sourceData),
                pending.sourceOrigin);
        // The document that a worker's navigate() brought: it answers with
        // it if it is the worker's origin's.
        auto entry =
            data.frameIdentifier ? navigations().find(*data.frameIdentifier) : navigations().end();
        if (entry != navigations().end() && entry->value->client != data.identifier &&
            data.type == ServiceWorkerClientType::Window) {
            auto navigation = WTF::move(entry->value);
            navigations().remove(entry);
            RefPtr worker = swServer->workerByID(navigation->worker);
            if (worker && worker->origin() == origin)
                navigation->done(std::optional<ServiceWorkerClientData>{data});
            else navigation->done(std::optional<ServiceWorkerClientData>{});
        }
    }
    swServer->registerServiceWorkerClient(WTF::move(origin), WTF::move(data), controller,
                                          WTF::move(userAgent), creating);
}

void ClientConnection::matchRegistration(SecurityOriginData &&topOrigin, const URL &url,
                                         RegistrationCallback &&done) {
    later([topOrigin = WTF::move(topOrigin), url = URL{url}, done = WTF::move(done)]() mutable {
        registrationStore->refresh(topOrigin);
        serverConnection->doRegistrationMatching(topOrigin, url, WTF::move(done));
    });
}

void ClientConnection::getRegistrations(SecurityOriginData &&topOrigin, const URL &url,
                                        GetRegistrationsCallback &&done) {
    later([topOrigin = WTF::move(topOrigin), url = URL{url}, done = WTF::move(done)]() mutable {
        registrationStore->refresh(topOrigin);
        swServer->getRegistrations(topOrigin, url, WTF::move(done));
    });
}

void ClientConnection::whenRegistrationReady(const SecurityOriginData &topOrigin, const URL &url,
                                             WhenRegistrationReadyCallback &&done) {
    later([topOrigin, url = URL{url}, done = WTF::move(done)]() mutable {
        registrationStore->refresh(topOrigin);
        serverConnection->whenRegistrationReady(
            topOrigin, url,
            [done = WTF::move(done)](std::optional<ServiceWorkerRegistrationData> &&data) mutable {
                if (data) done(WTF::move(*data));
            });
    });
}

void ClientConnection::addServiceWorkerRegistrationInServer(
    ServiceWorkerRegistrationIdentifier registration) {
    later([registration] { serverConnection->addServiceWorkerRegistrationInServer(registration); });
}

void ClientConnection::removeServiceWorkerRegistrationInServer(
    ServiceWorkerRegistrationIdentifier registration) {
    later([registration] {
        serverConnection->removeServiceWorkerRegistrationInServer(registration);
    });
}

// As WebKit's WebSWServerConnection::scheduleUnregisterJobInServer.
void ClientConnection::scheduleUnregisterJobInServer(
    ServiceWorkerRegistrationIdentifier registration, ServiceWorkerOrClientIdentifier source,
    CompletionHandler<void(ExceptionOr<bool> &&)> &&done) {
    later([registration, source, done = WTF::move(done)]() mutable {
        RefPtr serverRegistration = swServer->getRegistration(registration);
        if (!serverRegistration) return done(false);
        auto url = WTF::switchOn(
            source,
            [](ScriptExecutionContextIdentifier client) {
                auto origin = clientOrigins().getOptional(client);
                auto data = origin ? swServer->serviceWorkerClientWithOriginByID(*origin, client)
                                   : std::nullopt;
                return data ? data->url : URL();
            },
            [](ServiceWorkerIdentifier worker) {
                RefPtr serverWorker = swServer->workerByID(worker);
                return serverWorker ? serverWorker->data().scriptURL : URL();
            });
        if (!url.isValid())
            return done(Exception{ExceptionCode::InvalidStateError, "Client is unknown"_s});
        auto job = ServiceWorkerJobIdentifier::generate();
        serverConnection->unregisters.add(job, WTF::move(done));
        swServer->scheduleUnregisterJob({serverConnection->identifier(), job}, *serverRegistration,
                                        source, WTF::move(url));
    });
}

void ClientConnection::registerServiceWorkerInServer(ServiceWorkerIdentifier worker) {
    later([worker] { serverConnection->registerServiceWorkerInServer(worker); });
}

void ClientConnection::unregisterServiceWorkerInServer(ServiceWorkerIdentifier worker) {
    later([worker] { serverConnection->unregisterServiceWorkerInServer(worker); });
}

void ClientConnection::didResolveRegistrationPromise(const ServiceWorkerRegistrationKey &key) {
    later([key = ServiceWorkerRegistrationKey{key}] {
        serverConnection->didResolveRegistrationPromise(key);
    });
}

// As WebKit's WebSWServerConnection::postMessageToServiceWorker.
void ClientConnection::postMessageToServiceWorker(ServiceWorkerIdentifier destination,
                                                  MessageWithMessagePorts &&message,
                                                  const ServiceWorkerOrClientIdentifier &source) {
    later([destination, message = WTF::move(message), source]() mutable {
        RefPtr worker = swServer->workerByID(destination);
        if (!worker) return;
        std::optional<ServiceWorkerOrClientData> data;
        WTF::switchOn(
            source,
            [&](ServiceWorkerIdentifier identifier) {
                if (RefPtr sourceWorker = swServer->workerByID(identifier))
                    data = ServiceWorkerOrClientData{sourceWorker->data()};
            },
            [&](ScriptExecutionContextIdentifier identifier) {
                if (auto client = worker->findClientByIdentifier(identifier))
                    data = ServiceWorkerOrClientData{*client};
            });
        if (!data) return;
        swServer->runServiceWorkerIfNecessary(
            destination, [destination, message = WTF::move(message),
                          data = WTF::move(*data)](SWServerToContextConnection *context) mutable {
                auto *proxy =
                    context ? SWContextManager::singleton().serviceWorkerThreadProxy(destination)
                            : nullptr;
                if (proxy) proxy->fireMessageEvent(WTF::move(message), WTF::move(data));
            });
    });
}

SWServerConnectionIdentifier ClientConnection::serverConnectionIdentifier() const {
    return serverConnection->identifier();
}

void ClientConnection::finishFetchingScriptInServer(const ServiceWorkerJobDataIdentifier &job,
                                                    ServiceWorkerRegistrationKey &&key,
                                                    WorkerFetchResult &&result) {
    later([job, key = WTF::move(key), result = WTF::move(result)]() mutable {
        serverConnection->finishFetchingScriptInServer(job, key, WTF::move(result));
    });
}

void ClientConnection::scheduleJobInServer(const ServiceWorkerJobData &data) {
    later([data = ServiceWorkerJobData{data}]() mutable {
        if (data.scopeURL.isNull())
            return clientConnection->jobRejectedInServer(
                data.identifier().jobIdentifier,
                ExceptionData{ExceptionCode::InvalidStateError, "Scope URL is empty"_s});
        registrationStore->refresh(data.topOrigin);
        swServer->scheduleJob(WTF::move(data));
    });
}

class Provider final : public ServiceWorkerProvider {
    SWClientConnection &serviceWorkerConnection() final { return *clientConnection; }

    SWClientConnection *existingServiceWorkerConnection() final { return clientConnection; }

    void terminateWorkerForTesting(ServiceWorkerIdentifier worker,
                                   CompletionHandler<void()> &&done) final {
        SWContextManager::singleton().terminateWorker(
            worker, SWContextManager::syncWorkerTerminationTimeout,
            [done = WTF::move(done)]() mutable { done(); });
    }
};

class ContextConnection;

Vector<Ref<ContextConnection>> &contextConnections() {
    static NeverDestroyed<Vector<Ref<ContextConnection>>> connections;
    return connections;
}

// The workers' side of the server (WebKit's WebSWServerToContextConnection
// and its context process's WebSWContextManagerConnection in one): it runs
// them here, through WebCore's SWContextManager.
class ContextConnection final : public SWServerToContextConnection {
public:
    static Ref<ContextConnection> create(SWServer &server, Site &&site,
                                         std::optional<ScriptExecutionContextIdentifier> page) {
        return adoptRef(*new ContextConnection(server, WTF::move(site), page));
    }

private:
    ContextConnection(SWServer &server, Site &&site,
                      std::optional<ScriptExecutionContextIdentifier> page)
        : SWServerToContextConnection(server, WTF::move(site), page) { }

    // As WebKit's WebSWContextManagerConnection::installServiceWorker.
    void installServiceWorkerContext(const ServiceWorkerContextData &data,
                                     const ServiceWorkerData &worker, const String &userAgent,
                                     WorkerThreadMode mode,
                                     OptionSet<AdvancedPrivacyProtections> protections) final {
        Ref page = createWorkerPage();
        page->setupForRemoteWorker(data.scriptURL, data.registration.key.topOrigin(),
                                   data.referrerPolicy, protections);
        String agent = userAgent;
        if (RefPtr frame = page->localMainFrame(); frame && agent.isNull())
            agent = frame->loader().userAgent(data.scriptURL);
        auto appInitiated = data.lastNavigationWasAppInitiated;
        Ref proxy = ServiceWorkerThreadProxy::create(WTF::move(page), data.copy(),
                                                     ServiceWorkerData{worker}, WTF::move(agent),
                                                     mode, cacheStorageProvider(),
                                                     workerNotificationClient());
        if (appInitiated)
            proxy->setLastNavigationWasAppInitiated(*appInitiated ==
                                                    LastNavigationWasAppInitiated::Yes);
        workers.add(worker.identifier);
        SWContextManager::singleton().registerServiceWorkerThreadForInstall(WTF::move(proxy));
    }

    void updateAppInitiatedValue(ServiceWorkerIdentifier worker,
                                 LastNavigationWasAppInitiated value) final {
        if (auto *proxy = SWContextManager::singleton().serviceWorkerThreadProxy(worker))
            proxy->setLastNavigationWasAppInitiated(value == LastNavigationWasAppInitiated::Yes);
    }

    void fireInstallEvent(ServiceWorkerIdentifier worker) final {
        SWContextManager::singleton().fireInstallEvent(worker);
    }

    void fireActivateEvent(ServiceWorkerIdentifier worker) final {
        SWContextManager::singleton().fireActivateEvent(worker);
    }

    void terminateWorker(ServiceWorkerIdentifier worker) final {
        SWContextManager::singleton().terminateWorker(
            worker, SWContextManager::workerTerminationTimeout, nullptr);
    }

    // The registration's file holds the scripts already.
    void didSaveScriptsToDisk(ServiceWorkerIdentifier, const ScriptBuffer &,
                              const MemoryCompactRobinHoodHashMap<URL, ScriptBuffer> &) final { }

    // A notification closed by a script (serviceWorkerNotificationClosed): the
    // desktop's notices tell no click.
    void fireNotificationEvent(ServiceWorkerIdentifier worker, const NotificationData &data,
                               NotificationEventType type,
                               CompletionHandler<void(bool)> &&done) final {
        SWContextManager::singleton().fireNotificationEvent(worker, NotificationData{data}, type,
                                                            WTF::move(done));
    }

    // Push and background fetch are not offered.
    void firePushEvent(
        ServiceWorkerIdentifier, const std::optional<Vector<uint8_t>> &,
        std::optional<NotificationPayload> &&payload,
        CompletionHandler<void(bool, std::optional<NotificationPayload> &&)> &&done) final {
        done(false, WTF::move(payload));
    }

    void fireBackgroundFetchEvent(ServiceWorkerIdentifier, const BackgroundFetchInformation &,
                                  CompletionHandler<void(bool)> &&done) final {
        done(false);
    }

    void fireBackgroundFetchClickEvent(ServiceWorkerIdentifier, const BackgroundFetchInformation &,
                                       CompletionHandler<void(bool)> &&done) final {
        done(false);
    }

    ProcessIdentifier webProcessIdentifier() const final { return Process::identifier(); }

    // A new page of the desktop's, in a process of its own: no client here.
    void openWindow(ServiceWorkerIdentifier, const URL &url, OpenWindowCallback &&done) final {
        if (browserOpen(url)) return done(std::optional<ServiceWorkerClientData>{});
        done(makeUnexpected(ExceptionData{ExceptionCode::TypeError, "The page did not open"_s}));
    }

    // The server has removed it: its workers stop, and it goes once this call
    // returns.
    void connectionIsNoLongerNeeded() final {
        for (auto worker : std::exchange(workers, {}))
            SWContextManager::singleton().terminateWorker(
                worker, SWContextManager::workerTerminationTimeout, nullptr);
        later([connection = Ref{*this}] {
            contextConnections().removeFirstMatching(
                [&](auto &item) { return item.ptr() == connection.ptr(); });
        });
    }

    void terminateDueToUnresponsiveness() final { }

    void setInspectable(ServiceWorkerIsInspectable) final { }

    // The workers it started, to stop with it.
    HashSet<ServiceWorkerIdentifier> workers;
};

// WindowClient.navigate(): the client's document loads the address; the
// answer is the document that replaces it, once that registers, if it is the
// worker's origin's.
void navigateClient(ScriptExecutionContextIdentifier client, ServiceWorkerIdentifier worker,
                    const URL &url, SWContextManager::Connection::NavigateCallback &&done) {
    RefPtr serverWorker = swServer->workerByID(worker);
    if (!serverWorker) return done(Exception{ExceptionCode::TypeError, "no service worker"_s});
    if (!serverWorker->isClientActiveServiceWorker(client))
        return done(Exception{ExceptionCode::TypeError,
                              "service worker is not the client active service worker"_s});
    auto data = serverWorker->findClientByIdentifier(client);
    RefPtr document = Document::allDocumentsMap().get(client);
    if (!data || !data->frameIdentifier || !document)
        return done(Exception{ExceptionCode::TypeError, "cannot navigate service worker client"_s});
    auto frame = *data->frameIdentifier;
    document->navigateFromServiceWorker(
        url, [client, worker, frame, document = Ref{*document},
              done = WTF::move(done)](ScheduleLocationChangeResult result) mutable {
            switch (result) {
                case ScheduleLocationChangeResult::Stopped:
                    return done(Exception{ExceptionCode::TypeError, "navigate failed"_s});
                case ScheduleLocationChangeResult::Completed:
                    return done(std::optional{ServiceWorkerClientData::from(document)});
                case ScheduleLocationChangeResult::Started: break;
            }
            if (auto older = navigations().take(frame))
                older->done(std::optional<ServiceWorkerClientData>{});
            navigations().add(frame,
                              makeUnique<Navigation>(Navigation{client, worker, WTF::move(done)}));
        });
}

void abandonFetches(ServiceWorkerIdentifier);

// What the workers tell the server and ask of the pages (WebKit's
// WebSWContextManagerConnection's messages to its network and UI processes):
// on a later turn, in order.
class ContextManagerConnection final : public SWContextManager::Connection,
                                       public RefCounted<ContextManagerConnection> {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(ContextManagerConnection);

public:
    void ref() const final { RefCounted::ref(); }

    void deref() const final { RefCounted::deref(); }

private:
    static SWServerToContextConnection *contextOf(ServiceWorkerIdentifier worker) {
        RefPtr serverWorker = SWServerWorker::existingWorkerForIdentifier(worker);
        return serverWorker ? serverWorker->contextConnection() : nullptr;
    }

    void establishConnection(CompletionHandler<void()> &&done) final { done(); }

    void postMessageToServiceWorkerClient(const ScriptExecutionContextIdentifier &client,
                                          const MessageWithMessagePorts &message,
                                          ServiceWorkerIdentifier source,
                                          const SecurityOriginData &origin) final {
        later([client, message, source, origin] {
            swServer->postMessageToServiceWorkerClient(
                client, message, source, origin,
                [](auto client, auto &message, auto &sourceData, auto &origin) {
                    clientConnection->postMessageToServiceWorkerClient(
                        client, MessageWithMessagePorts{message}, ServiceWorkerData{sourceData},
                        origin);
                });
        });
    }

    void serviceWorkerStarted(std::optional<ServiceWorkerJobDataIdentifier> job,
                              ServiceWorkerIdentifier worker, bool handlesFetch) final {
        later([job, worker, handlesFetch] {
            if (auto *context = contextOf(worker))
                context->scriptContextStarted(job, worker, handlesFetch);
        });
    }

    void serviceWorkerFailedToStart(std::optional<ServiceWorkerJobDataIdentifier> job,
                                    ServiceWorkerIdentifier worker, const String &message) final {
        later([job, worker, message = String{message}] {
            if (auto *context = contextOf(worker))
                context->scriptContextFailedToStart(job, worker, message);
        });
    }

    void didFinishInstall(std::optional<ServiceWorkerJobDataIdentifier> job,
                          ServiceWorkerIdentifier worker, bool succeeded) final {
        later([job, worker, succeeded] {
            if (auto *context = contextOf(worker))
                context->didFinishInstall(job, worker, succeeded);
        });
    }

    void didFinishActivation(ServiceWorkerIdentifier worker) final {
        later([worker] {
            if (auto *context = contextOf(worker)) context->didFinishActivation(worker);
        });
    }

    void setServiceWorkerHasPendingEvents(ServiceWorkerIdentifier worker, bool pending) final {
        later([worker, pending] {
            if (auto *context = contextOf(worker))
                context->setServiceWorkerHasPendingEvents(worker, pending);
        });
    }

    void workerTerminated(ServiceWorkerIdentifier worker) final {
        later([worker] {
            abandonFetches(worker);
            if (auto *context = contextOf(worker)) context->workerTerminated(worker);
        });
    }

    void skipWaiting(ServiceWorkerIdentifier worker, CompletionHandler<void()> &&done) final {
        later([worker, done = WTF::move(done)]() mutable {
            if (RefPtr serverWorker = SWServerWorker::existingWorkerForIdentifier(worker))
                serverWorker->skipWaiting();
            done();
        });
    }

    void setScriptResource(ServiceWorkerIdentifier worker, const URL &url,
                           const ServiceWorkerContextData::ImportedScript &script) final {
        later([worker, url = URL{url},
               script = ServiceWorkerContextData::ImportedScript{script}]() mutable {
            if (auto *context = contextOf(worker))
                context->setScriptResource(worker, WTF::move(url), WTF::move(script));
        });
    }

    void findClientByVisibleIdentifier(ServiceWorkerIdentifier worker, const String &client,
                                       FindClientByIdentifierCallback &&done) final {
        later([worker, client = String{client}, done = WTF::move(done)]() mutable {
            if (auto *context = contextOf(worker))
                return context->findClientByVisibleIdentifier(worker, client, WTF::move(done));
            done(std::nullopt);
        });
    }

    void matchAll(ServiceWorkerIdentifier worker, const ServiceWorkerClientQueryOptions &options,
                  ServiceWorkerClientsMatchAllCallback &&done) final {
        later([worker, options, done = WTF::move(done)]() mutable {
            if (auto *context = contextOf(worker))
                return context->matchAll(worker, options, WTF::move(done));
            done({});
        });
    }

    void claim(ServiceWorkerIdentifier worker,
               CompletionHandler<void(ExceptionOr<void> &&)> &&done) final {
        later([worker, done = WTF::move(done)]() mutable {
            auto *context = contextOf(worker);
            if (!context) return done({});
            context->claim(worker,
                           [done = WTF::move(done)](std::optional<ExceptionData> &&error) mutable {
                               if (error) return done(error->toException());
                               done({});
                           });
        });
    }

    void focus(ScriptExecutionContextIdentifier client,
               CompletionHandler<void(std::optional<ServiceWorkerClientData> &&)> &&done) final {
        later([client, done = WTF::move(done)]() mutable { focusClient(client, WTF::move(done)); });
    }

    void openWindow(ServiceWorkerIdentifier, const URL &url, OpenWindowCallback &&done) final {
        later([url = URL{url}, done = WTF::move(done)]() mutable {
            if (browserOpen(url)) return done(std::optional<ServiceWorkerClientData>{});
            done(Exception{ExceptionCode::TypeError, "The page did not open"_s});
        });
    }

    void navigate(ScriptExecutionContextIdentifier client, ServiceWorkerIdentifier worker,
                  const URL &url, NavigateCallback &&done) final {
        later([client, worker, url = URL{url}, done = WTF::move(done)]() mutable {
            navigateClient(client, worker, url, WTF::move(done));
        });
    }

    void didFailHeartBeatCheck(ServiceWorkerIdentifier worker) final {
        later([worker] {
            if (auto *context = contextOf(worker)) context->didFailHeartBeatCheck(worker);
        });
    }

    void setAsInspected(ServiceWorkerIdentifier worker, bool inspected) final {
        later([worker, inspected] {
            if (auto *context = contextOf(worker)) context->setAsInspected(worker, inspected);
        });
    }

    bool isThrottleable() const final { return false; }

    PageIdentifier pageIdentifier() const final { return page; }

    void stop() final { }

    void reportConsoleMessage(ServiceWorkerIdentifier, MessageSource, MessageLevel, const String &,
                              unsigned long) final { }

    void removeNavigationFetch(SWServerConnectionIdentifier, FetchIdentifier) final { }

    PageIdentifier page{PageIdentifier::generate()};
};

class Delegate final : public SWServerDelegate {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(Delegate);

public:
    // The server keeps checked pointers to it; it lives as long as the process.
    uint32_t checkedPtrCount() const final { return 0; }

    uint32_t checkedPtrCountWithoutThreadCheck() const final { return 0; }

    void incrementCheckedPtrCount() const final { }

    void decrementCheckedPtrCount() const final { }

    void setDidBeginCheckedPtrDeletion() final { }

private:
    void softUpdate(ServiceWorkerJobData &&job, bool refresh, ResourceRequest &&request,
                    CompletionHandler<void(WorkerFetchResult &&)> &&done) final {
        ScriptLoader::start(WTF::move(job), refresh, WTF::move(request), WTF::move(done));
    }

    // On the next turn, as after WebKit's round trip to its UI process; the
    // server needs it added before it is told.
    void createContextConnection(const Site &site, std::optional<ProcessIdentifier>,
                                 std::optional<ScriptExecutionContextIdentifier> page,
                                 CrossOriginEmbedderPolicyValue policy,
                                 CompletionHandler<void()> &&done) final {
        later([site = Site{site}, page, policy, done = WTF::move(done)]() mutable {
            Ref connection = ContextConnection::create(*swServer, WTF::move(site), page);
            connection->setCrossOriginEmbedderPolicyValue(policy);
            contextConnections().append(connection);
            swServer->addContextConnection(connection);
            done();
        });
    }

    void appBoundDomains(CompletionHandler<void(HashSet<RegistrableDomain> &&)> &&done) final {
        done({});
    }

    void addAllowedFirstPartyForCookies(ProcessIdentifier, std::optional<ProcessIdentifier>,
                                        RegistrableDomain &&) final { }

    void requestBackgroundFetchPermission(const ClientOrigin &,
                                          CompletionHandler<void(bool)> &&done) final {
        done(false);
    }

    RefPtr<BackgroundFetchRecordLoader>
    createBackgroundFetchRecordLoader(BackgroundFetchRecordLoaderClient &,
                                      const BackgroundFetchRequest &, size_t,
                                      const ClientOrigin &) final {
        return nullptr;
    }

    Ref<BackgroundFetchStore> createBackgroundFetchStore() final {
        return adoptRef(*new BackgroundFetches);
    }

    RefPtr<SWRegistrationStore> createRegistrationStore(SWServer &) final {
        Ref store = adoptRef(*new Store);
        registrationStore = store.ptr();
        return store;
    }
};

// A request that a worker's fetch event answers, from the event to the
// loader's end (WebKit's ServiceWorkerFetchTask), or that a preload or a
// static route's cache answers.
struct Fetch {
    WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(Fetch);

    RefPtr<SubresourceLoader> loader;
    // Loads the request as if no worker had taken it.
    Function<void()> otherwise;
    // The worker that answers; none once a preload or a cache does.
    std::optional<ServiceWorkerIdentifier> worker;
    std::optional<ServiceWorkerRegistrationIdentifier> registration;
    bool navigation = false;
    // The fetch event went to the worker's thread.
    bool dispatched = false;
    // The registration looks for a new script once the fetch is answered,
    // or not (SWServerRegistration::shouldSoftUpdate).
    bool softUpdate = false;
    bool responded = false;
    // The loader has not yet taken the response.
    bool waiting = false;
    // The worker did not answer: the request loads as usual once the loader
    // no longer defers.
    bool unhandled = false;
    Deque<Function<void()>> steps;
    // A Blob body, read here (readBlob); the loader goes before its client.
    RefPtr<FetchLoaderClient> blobClient;
    RefPtr<FetchLoader> blob;
};

HashMap<FetchIdentifier, std::unique_ptr<Fetch>> &fetches() {
    static NeverDestroyed<HashMap<FetchIdentifier, std::unique_ptr<Fetch>>> fetches;
    return fetches;
}

Fetch *findFetch(FetchIdentifier identifier) {
    auto entry = fetches().find(identifier);
    return entry == fetches().end() ? nullptr : entry->value.get();
}

class Preload;
void arrived(Preload &);
void passOn(Preload &);

// A navigation's preload (WebKit's ServiceWorkerNavigationPreloader), or the
// network's side of a request that a static route races against the fetch
// handler: its request goes to the network beside the fetch event. One fetch
// reads its response and body (passOn): the request it was made for, when
// the worker answers with it or the race goes to the network, or the
// worker's own fetch of event.preloadResponse's body.
class Preload final : public ResourceHandleClient {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(Preload);

public:
    Preload(FetchIdentifier fetch, bool race) : fetch(fetch), race(race) { }

    void start(ResourceRequest &&request) {
        handle = ResourceHandle::create(nullptr, request, this, false, true,
                                        ContentEncodingSniffingPolicy::Default, nullptr, false);
        if (!handle) didFail(nullptr, ResourceError{ResourceError::Type::General});
    }

    void stop() {
        if (handle) handle->cancel();
    }

    // The race's network side, or the preload a fetch may read, while none reads it.
    bool unreadRace() const { return race && !reader; }
    bool unreadPreload() const { return !race && !reader; }

    // The fetch it was made for, which names it.
    const FetchIdentifier fetch;
    const bool race;
    // The fetch event has its response or failure (tellWorker).
    bool told = false;
    std::optional<FetchIdentifier> reader;
    ResourceResponse response;
    ResourceError error;
    // The body that came before the reader took it, and the load's end.
    Vector<Ref<SharedBuffer>> body;
    std::optional<NetworkLoadMetrics> metrics;
    // What went to the reader: its response, and its end.
    bool forwarded = false;
    bool ended = false;

private:
    // A redirect is its response, an opaque one with no body.
    void willSendRequestAsync(ResourceHandle *, ResourceRequest &&, ResourceResponse &&redirect,
                              CompletionHandler<void(ResourceRequest &&)> &&next) final {
        next({});
        metrics = NetworkLoadMetrics{};
        received(WTF::move(redirect));
    }

    void didReceiveResponseAsync(ResourceHandle *, ResourceResponse &&value,
                                 CompletionHandler<void()> &&next) final {
        next();
        received(WTF::move(value));
    }

    void didReceiveBuffer(ResourceHandle *, const FragmentedSharedBuffer &buffer, int) final {
        body.append(buffer.makeContiguous());
        passOn(*this);
    }

    void didFinishLoading(ResourceHandle *, const NetworkLoadMetrics &value) final {
        metrics = value;
        passOn(*this);
    }

    void didFail(ResourceHandle *, const ResourceError &value) final {
        error = value;
        if (response.isNull()) return arrived(*this);
        passOn(*this);
    }

    void wasBlocked(ResourceHandle *) final {
        didFail(nullptr, ResourceError{ResourceError::Type::AccessControl});
    }

    void cannotShowURL(ResourceHandle *) final {
        didFail(nullptr, ResourceError{ResourceError::Type::General});
    }

    // As WebKit's preloader takes it.
    void received(ResourceResponse &&value) {
        if (value.isRedirection()) value.setTainting(ResourceResponse::Tainting::Opaqueredirect);
        value.setRedirected(false);
        response = WTF::move(value);
        arrived(*this);
    }

    RefPtr<ResourceHandle> handle;
};

// By the fetch each was made for.
HashMap<FetchIdentifier, std::unique_ptr<Preload>> &preloads() {
    static NeverDestroyed<HashMap<FetchIdentifier, std::unique_ptr<Preload>>> preloads;
    return preloads;
}

Preload *findPreload(FetchIdentifier fetch) {
    auto entry = preloads().find(fetch);
    return entry == preloads().end() ? nullptr : entry->value.get();
}

// Its load stops now; it goes on the event loop's next turn, as its handle
// may be calling it.
void dropPreload(FetchIdentifier fetch) {
    auto preload = preloads().take(fetch);
    if (!preload) return;
    preload->stop();
    later([preload = WTF::move(preload)] { });
}

// A fetch ended: so do the preload made for it, unless another fetch reads
// it, and the one it read.
void endPreloadsOf(FetchIdentifier identifier) {
    Vector<FetchIdentifier> ended;
    for (auto &[fetch, preload] : preloads())
        if (preload->reader ? *preload->reader == identifier : fetch == identifier)
            ended.append(fetch);
    for (auto fetch : ended) dropPreload(fetch);
}

// The fetch, out of the table, at its end.
std::unique_ptr<Fetch> takeFetch(FetchIdentifier identifier) {
    auto fetch = fetches().take(identifier);
    if (fetch) endPreloadsOf(identifier);
    return fetch;
}

// A race that the worker answered first: the network's side stops.
void endRace(FetchIdentifier identifier) {
    if (auto *preload = findPreload(identifier); preload && preload->unreadRace())
        dropPreload(identifier);
}

// Kept while it takes a step: the step may end the fetch, and the fetch its
// loader.
Ref<ResourceLoader> loaderOf(Fetch &fetch) { return *fetch.loader; }

void scheduleSoftUpdate(Fetch &fetch) {
    if (!std::exchange(fetch.softUpdate, false) || !fetch.registration) return;
    if (RefPtr registration = swServer->getRegistration(*fetch.registration))
        registration->scheduleSoftUpdate(
            fetch.loader->request().isAppInitiated() ? IsAppInitiated::Yes : IsAppInitiated::No);
}

// The requests matched to a registration again after a redirect (WebKit's
// shouldTryToMatchRegistrationOnRedirection): a navigation's, and a worker
// script's when a worker answered with the redirect.
bool rematches(const FetchOptions &options, bool redirectedByWorker) {
    if (options.mode == FetchOptions::Mode::Navigate) return true;
    return redirectedByWorker && (options.destination == FetchOptions::Destination::Worker ||
                                  options.destination == FetchOptions::Destination::Sharedworker);
}

// The navigations that went to the network, matched again when it redirects
// them (serviceWorkerMayTakeRedirect). Other requests stay with the network
// once they fell back to it, as the standard says
// (https://github.com/w3c/ServiceWorker/issues/1289).
Vector<WeakPtr<ResourceLoader>> &networkLoads() {
    static NeverDestroyed<Vector<WeakPtr<ResourceLoader>>> loads;
    return loads;
}

// The loads that ended go.
void remember(SubresourceLoader &loader) {
    if (!rematches(loader.options(), false)) return;
    auto &loads = networkLoads();
    loads.removeAllMatching([](auto &load) { return !load || load->reachedTerminalState(); });
    loads.append(WeakPtr<ResourceLoader>{loader});
}

// The loader as if no worker had taken its request; in Only mode, which
// DocumentThreadableLoader uses to try a worker before a CORS preflight, a
// cancellation, after which it sends the preflight.
void fallBack(SubresourceLoader &loader, Function<void()> &&otherwise) {
    if (loader.reachedTerminalState()) return;
    if (loader.options().serviceWorkersMode == ServiceWorkersMode::Only)
        return static_cast<ResourceLoader &>(loader).didFail(
            ResourceError{"SOS2"_s, 3, loader.request().url(), "No service worker answered"_s,
                          ResourceError::Type::Cancellation});
    remember(loader);
    otherwise();
}

// The steps that waited, once the loader is ready for them.
void resume(FetchIdentifier identifier) {
    while (auto *fetch = findFetch(identifier)) {
        if (fetch->waiting || fetch->loader->defersLoading()) return;
        if (fetch->unhandled) {
            auto taken = takeFetch(identifier);
            return fallBack(*taken->loader, WTF::move(taken->otherwise));
        }
        if (fetch->steps.isEmpty()) return;
        fetch->steps.takeFirst()();
    }
}

// A step of the worker's answer: now, unless the loader is not ready for it.
void deliver(FetchIdentifier identifier, Function<void()> &&step) {
    auto *fetch = findFetch(identifier);
    if (!fetch) return;
    if (fetch->waiting || !fetch->steps.isEmpty() || fetch->loader->defersLoading())
        return fetch->steps.append(WTF::move(step));
    step();
}

void notHandled(FetchIdentifier identifier) {
    auto *fetch = findFetch(identifier);
    if (!fetch) return;
    scheduleSoftUpdate(*fetch);
    fetch->worker = std::nullopt;
    // A raced request takes the network's answer (WebKit's didNotHandle).
    if (auto *preload = findPreload(identifier); preload && preload->unreadRace()) {
        preload->reader = identifier;
        return passOn(*preload);
    }
    fetch->unhandled = true;
    resume(identifier);
}

// The worker's own answer: it ends a race with the network, and the page sees
// where the response came from.
ResourceResponse fromWorker(FetchIdentifier identifier, ResourceResponse &&response) {
    endRace(identifier);
    response.setSource(ResourceResponse::Source::ServiceWorker);
    return WTF::move(response);
}

// The worker's answer, or the network's or a cache's in its stead.
void respond(FetchIdentifier identifier, ResourceResponse &&response) {
    auto *fetch = findFetch(identifier);
    if (!fetch) return;
    scheduleSoftUpdate(*fetch);
    fetch->responded = true;
    fetch->waiting = true;
    loaderOf(*fetch)->didReceiveResponse(WTF::move(response), [identifier] {
        if (auto *fetch = findFetch(identifier)) {
            fetch->waiting = false;
            resume(identifier);
        }
    });
}

void receive(FetchIdentifier identifier, const SharedBuffer &data) {
    if (auto *fetch = findFetch(identifier))
        loaderOf(*fetch)->didReceiveData(data, data.size(), DataPayloadBytes);
}

// The fetch ends on the worker's side too, if its body was a Blob read here.
void endBlobRead(FetchIdentifier identifier, Fetch &fetch) {
    if (fetch.blob && fetch.worker)
        SWContextManager::singleton().removeFetch(*fetch.worker, serverConnection->identifier(),
                                                  identifier, fetch.navigation);
}

void finished(FetchIdentifier identifier, const NetworkLoadMetrics &metrics) {
    auto fetch = takeFetch(identifier);
    if (!fetch) return;
    endBlobRead(identifier, *fetch);
    loaderOf(*fetch)->didFinishLoading(metrics);
}

void failed(FetchIdentifier identifier, const ResourceError &error) {
    auto fetch = takeFetch(identifier);
    if (!fetch) return;
    scheduleSoftUpdate(*fetch);
    endBlobRead(identifier, *fetch);
    loaderOf(*fetch)->didFail(error);
}

bool startFetch(SubresourceLoader &, Function<void()> &otherwise);
void begin(SubresourceLoader &, SWServerWorker &, SWServerRegistration &, bool softUpdate,
           bool race, Function<void()> &&otherwise);

// After a redirect the worker (or a preload) answered with: a navigation's
// or a worker script's new request is matched again (WebKit's
// shouldTryToMatchRegistrationOnRedirection), now that the document loader
// has given up the client it reserved; a subresource's goes to the same
// worker (WebKit's ServiceWorkerFetchTask::continueFetchTaskWith).
void redirectedOn(FetchIdentifier identifier,
                  std::optional<ServiceWorkerIdentifier> workerIdentifier) {
    auto fetch = takeFetch(identifier);
    if (!fetch || fetch->loader->reachedTerminalState()) return;
    Ref loader = *fetch->loader;
    if (rematches(loader->options(), true)) {
        if (!startFetch(loader, fetch->otherwise)) fallBack(loader, WTF::move(fetch->otherwise));
        return;
    }
    RefPtr worker = workerIdentifier ? swServer->workerByID(*workerIdentifier) : nullptr;
    RefPtr registration =
        fetch->registration ? swServer->getRegistration(*fetch->registration) : nullptr;
    if (!worker || !registration) return fallBack(loader, WTF::move(fetch->otherwise));
    begin(loader, *worker, *registration, false, false, WTF::move(fetch->otherwise));
}

// The worker (or a preload) answered with a redirect: the loader follows it
// as it follows the network's.
void redirected(FetchIdentifier identifier, ResourceResponse &&response) {
    auto *fetch = findFetch(identifier);
    if (!fetch) return;
    scheduleSoftUpdate(*fetch);
    fetch->waiting = true;
    auto worker = fetch->worker;
    auto request = fetch->loader->request().redirectedRequest(response, true,
                                                              ResourceRequest::ShouldSetHash::Yes);
    loaderOf(*fetch)->willSendRequest(
        WTF::move(request), response, [identifier, worker](ResourceRequest &&request) {
            if (!request.isNull())
                return later([identifier, worker] { redirectedOn(identifier, worker); });
            if (auto *fetch = findFetch(identifier)) cancelServiceWorkerFetch(*fetch->loader);
        });
}

// The fetch event learns of the preload's response, or of its failure, once
// it is dispatched with it (WebKit's sendNavigationPreloadUpdate).
void tellWorker(Preload &preload) {
    auto *fetch = findFetch(preload.fetch);
    if (preload.told || preload.race || !fetch || !fetch->dispatched || !fetch->worker) return;
    auto *proxy = SWContextManager::singleton().serviceWorkerThreadProxy(*fetch->worker);
    if (!proxy || (preload.response.isNull() && preload.error.isNull())) return;
    preload.told = true;
    if (!preload.response.isNull())
        proxy->navigationPreloadIsReady(serverConnection->identifier(), preload.fetch,
                                        ResourceResponse{preload.response});
    else
        proxy->navigationPreloadFailed(serverConnection->identifier(), preload.fetch,
                                       ResourceError{preload.error});
}

// The preload's response, or its failure before one. Raced, an OK response
// that comes before the worker's answers the request in its stead; any other
// leaves it to the worker (WebKit's preloadResponseIsReady).
void arrived(Preload &preload) {
    auto *fetch = findFetch(preload.fetch);
    if (!preload.unreadRace() || !fetch) {
        tellWorker(preload);
        return passOn(preload);
    }
    // The worker's answer may wait in steps for a loader that defers.
    if (fetch->responded || !fetch->steps.isEmpty() || !preload.error.isNull() ||
        !preload.response.isSuccessful())
        return dropPreload(preload.fetch);
    if (fetch->worker && fetch->dispatched) {
        if (auto *proxy = SWContextManager::singleton().serviceWorkerThreadProxy(*fetch->worker))
            proxy->cancelFetch(serverConnection->identifier(), preload.fetch);
    }
    fetch->worker = std::nullopt;
    preload.reader = preload.fetch;
    passOn(preload);
}

// What the preload has goes on to its reader, as the network's answer would;
// a redirect is followed by the request it was made for, and is a response
// to the worker (WebKit's processPreloadResponse and fromNavigationPreloader).
void passOn(Preload &preload) {
    if (!preload.reader || preload.ended || findPreload(preload.fetch) != &preload) return;
    auto reader = *preload.reader;
    auto &response = preload.response;
    if (!preload.forwarded && !response.isNull()) {
        preload.forwarded = true;
        if (reader == preload.fetch && response.isRedirection() &&
            response.httpHeaderFields().contains(HTTPHeaderName::Location)) {
            preload.ended = true;
            return deliver(reader, [reader, response = ResourceResponse{response}]() mutable {
                redirected(reader, WTF::move(response));
            });
        }
        deliver(reader, [reader, response = ResourceResponse{response}]() mutable {
            respond(reader, WTF::move(response));
        });
    }
    if (preload.forwarded) {
        for (auto &chunk : std::exchange(preload.body, {}))
            deliver(reader, [reader, chunk = WTF::move(chunk)] { receive(reader, chunk); });
    }
    if (preload.forwarded && preload.metrics) {
        preload.ended = true;
        deliver(reader, [reader, metrics = *preload.metrics] { finished(reader, metrics); });
    } else if (!preload.error.isNull()) {
        preload.ended = true;
        deliver(reader, [reader, error = preload.error] { failed(reader, error); });
    }
}

// The worker answered with event.preloadResponse: the request reads the
// preload (WebKit's loadResponseFromPreloader), or, with none, loads as
// usual.
void readPreload(FetchIdentifier identifier) {
    auto *fetch = findFetch(identifier);
    auto *preload = findPreload(identifier);
    if (!fetch) return;
    if (!preload || !preload->unreadPreload()) return notHandled(identifier);
    fetch->worker = std::nullopt;
    preload->reader = identifier;
    passOn(*preload);
}

// Each runs on the worker's thread and passes copies to the page's thread,
// as WebKit's WebServiceWorkerFetchTaskClient sends them to its network
// process.
class FetchClient final : public ServiceWorkerFetch::Client {
public:
    // type: the navigation's (FrameLoader::loadType), Standard for others.
    static Ref<FetchClient> create(FetchIdentifier fetch, ServiceWorkerIdentifier worker,
                                   bool navigation, FrameLoadType type) {
        return adoptRef(*new FetchClient(fetch, worker, navigation, type));
    }

private:
    FetchClient(FetchIdentifier fetch, ServiceWorkerIdentifier worker, bool navigation,
                FrameLoadType type)
        : fetch(fetch), worker(worker), navigation(navigation), type(type) { }

    bool isReloadNavigation() const final { return isReload(type); }

    bool isHistoryNavigation() const final { return isBackForwardLoadType(type); }

    void didReceiveRedirection(const ResourceResponse &response) final {
        end([fetch = fetch, data = response.crossThreadData()]() mutable {
            redirected(fetch,
                       fromWorker(fetch, ResourceResponse::fromCrossThreadData(WTF::move(data))));
        });
    }

    void didReceiveResponse(ResourceResponse &&response) final {
        responded = true;
        send([fetch = fetch, data = response.crossThreadData()]() mutable {
            respond(fetch,
                    fromWorker(fetch, ResourceResponse::fromCrossThreadData(WTF::move(data))));
        });
    }

    void didReceiveData(const SharedBuffer &buffer) final {
        send([fetch = fetch, data = SharedBuffer::create(buffer.span())] { receive(fetch, data); });
    }

    void didReceiveFormDataAndFinish(Ref<FormData> &&form) final {
        if (RefPtr buffer = form->asSharedBuffer()) {
            didReceiveData(*buffer);
            return didFinish({});
        }
        auto url = form->asBlobURL();
        if (url.isNull())
            return didFail(ResourceError{"SOS2"_s, 0, URL(), "File uploads are not supported"_s});
        send([fetch = fetch, worker = worker, url = WTF::move(url).isolatedCopy()] {
            readBlob(fetch, worker, url);
        });
    }

    void didFail(const ResourceError &error) final {
        end([fetch = fetch, error = error.isolatedCopy()] { failed(fetch, error); });
    }

    void didFinish(const NetworkLoadMetrics &metrics) final {
        end([fetch = fetch, metrics = metrics.isolatedCopy()] { finished(fetch, metrics); });
    }

    void didNotHandle() final {
        end([fetch = fetch] { notHandled(fetch); });
    }

    void setCancelledCallback(Function<void()> &&callback) final {
        cancelled = WTF::move(callback);
    }

    // The worker answered with event.preloadResponse, untouched.
    void usePreload() final {
        end([fetch = fetch] { readPreload(fetch); });
    }

    void contextIsStopping() final {
        if (responded) return didFail(ResourceError{ResourceError::Type::Cancellation});
        didNotHandle();
    }

    void doCancel() final {
        if (auto callback = std::exchange(cancelled, nullptr)) callback();
    }

    // Dropped once the request no longer waits for this worker: the network
    // won its race, or it reads the preload.
    void send(Function<void()> &&step) {
        callOnMainThread([fetch = fetch, worker = worker, step = WTF::move(step)]() mutable {
            if (auto *entry = findFetch(fetch); entry && entry->worker == worker)
                deliver(fetch, WTF::move(step));
        });
    }

    // The last: the fetch also ends on the worker's side.
    void end(Function<void()> &&step) {
        send(WTF::move(step));
        callOnMainThread([fetch = fetch, worker = worker, navigation = navigation] {
            SWContextManager::singleton().removeFetch(worker, serverConnection->identifier(), fetch,
                                                      navigation);
        });
    }

    // A Blob body, read on the page's thread through the worker's document,
    // as WebKit reads it in the worker's process.
    static void readBlob(FetchIdentifier, ServiceWorkerIdentifier, const URL &);

    FetchIdentifier fetch;
    ServiceWorkerIdentifier worker;
    bool navigation;
    FrameLoadType type;
    bool responded = false;
    Function<void()> cancelled;
};

// The Blob's reader passes each step on a later turn: the fetch, and the
// reader with it, may go in a step.
class BlobClient final : public FetchLoaderClient, public RefCounted<BlobClient> {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(BlobClient);

public:
    static Ref<BlobClient> create(FetchIdentifier fetch) {
        return adoptRef(*new BlobClient(fetch));
    }

    void ref() const final { RefCounted::ref(); }

    void deref() const final { RefCounted::deref(); }

private:
    explicit BlobClient(FetchIdentifier fetch) : fetch(fetch) { }

    void didReceiveData(const SharedBuffer &buffer) final {
        later([fetch = fetch, data = SharedBuffer::create(buffer.span())]() mutable {
            deliver(fetch, [fetch, data = WTF::move(data)] { receive(fetch, data); });
        });
    }

    void didSucceed(const NetworkLoadMetrics &metrics) final {
        later([fetch = fetch, metrics = metrics.isolatedCopy()] {
            deliver(fetch, [fetch, metrics] { finished(fetch, metrics); });
        });
    }

    void didFail(const ResourceError &error) final {
        later([fetch = fetch, error = error.isolatedCopy()] {
            deliver(fetch, [fetch, error] { failed(fetch, error); });
        });
    }

    FetchIdentifier fetch;
};

void FetchClient::readBlob(FetchIdentifier identifier, ServiceWorkerIdentifier worker,
                           const URL &url) {
    auto *fetch = findFetch(identifier);
    if (!fetch) return;
    auto *proxy = SWContextManager::singleton().serviceWorkerThreadProxy(worker);
    Ref client = BlobClient::create(identifier);
    RefPtr loader = proxy ? proxy->createBlobLoader(client, url) : nullptr;
    if (!loader) return failed(identifier, internalError(url));
    fetch->blobClient = WTF::move(client);
    fetch->blob = WTF::move(loader);
}

FetchIdentifier addFetch(SubresourceLoader &loader, Function<void()> &&otherwise) {
    auto identifier = FetchIdentifier::generate();
    auto fetch = makeUnique<Fetch>();
    fetch->loader = &loader;
    fetch->otherwise = WTF::move(otherwise);
    fetch->navigation = loader.options().mode == FetchOptions::Mode::Navigate;
    fetches().add(identifier, WTF::move(fetch));
    return identifier;
}

// A static route to the registration's caches (WebKit's
// ServiceWorkerFetchTask::fromCache): what none holds loads from the network.
void fromCache(SubresourceLoader &loader, SWServerRegistration &registration,
               const String &cacheName, Function<void()> &&otherwise) {
    auto identifier = addFetch(loader, WTF::move(otherwise));
    auto coep = loader.frame() && loader.frame()->document()
                    ? loader.frame()->document()->crossOriginEmbedderPolicy()
                    : CrossOriginEmbedderPolicy{};
    matchCacheStorage(
        registration.key().clientOrigin(), loader.request(), cacheName, coep,
        [identifier](std::optional<DOMCacheEngine::CrossThreadRecord> &&record) {
            auto *fetch = findFetch(identifier);
            if (!fetch) return;
            if (!record) return notHandled(identifier);
            auto response = ResourceResponse::fromCrossThreadData(WTF::move(record->response));
            if (response.url().isNull()) response.setURL(URL{fetch->loader->request().url()});
            deliver(identifier, [identifier, response = WTF::move(response)]() mutable {
                respond(identifier, WTF::move(response));
            });
            if (auto *body = std::get_if<Ref<SharedBuffer>>(&record->responseBody))
                deliver(identifier,
                        [identifier, body = body->copyRef()] { receive(identifier, body); });
            deliver(identifier, [identifier] { finished(identifier, {}); });
        });
}

// A navigation's preload, if its registration enables it, or the network's
// side of a race; GET only (WebKit's ServiceWorkerFetchTask).
void startPreload(FetchIdentifier identifier, const ResourceRequest &request, bool navigation,
                  const NavigationPreloadState &state, bool race) {
    bool preload = navigation && state.enabled;
    if ((!preload && !race) || request.httpMethod() != "GET"_s || isLocalURL(request.url()))
        return;
    auto copy = request;
    if (preload)
        copy.setHTTPHeaderField(HTTPHeaderName::ServiceWorkerNavigationPreload, state.headerValue);
    preloads().add(identifier, makeUnique<Preload>(identifier, race)).iterator->value->start(
        WTF::move(copy));
}

// A navigation's, or a worker script's, request: the registration whose
// scope it falls in controls the client it makes, as WebKit's
// WebSWServerConnection::controlClient has it.
RefPtr<SWServerRegistration> control(SubresourceLoader &loader, LocalFrame &frame) {
    auto &options = loader.options();
    auto &request = loader.request();
    auto &url = request.url();
    RefPtr document = frame.document();
    auto topOrigin = frame.isMainFrame() && options.mode == FetchOptions::Mode::Navigate
                         ? SecurityOriginData::fromURLWithoutStrictOpaqueness(url)
                     : document ? document->topOrigin().data()
                                : SecurityOriginData{};
    if (topOrigin.isNull()) return nullptr;
    // This store answers at once.
    swServer->importRegistrationsForOrigin(topOrigin, [] { });
    if (!swServer->isImportCompletedForOrigin(topOrigin)) return nullptr;
    registrationStore->refresh(topOrigin);
    RefPtr registration = swServer->doRegistrationMatchingSync(topOrigin, url);
    if (!registration) return nullptr;
    ScriptExecutionContextIdentifier client{*options.resultingClientIdentifier,
                                            Process::identifier()};
    auto type = options.destination == FetchOptions::Destination::Worker
                    ? ServiceWorkerClientType::Worker
                : options.destination == FetchOptions::Destination::Sharedworker
                    ? ServiceWorkerClientType::Sharedworker
                    : ServiceWorkerClientType::Window;
    Vector<String> ancestors;
    if (options.mode == FetchOptions::Mode::Navigate) {
        for (RefPtr parent = frame.tree().parent(); parent; parent = parent->tree().parent()) {
            RefPtr origin = parent->frameDocumentSecurityOrigin();
            ancestors.append(origin ? origin->toString()
                                    : SecurityOrigin::opaqueOrigin().toString());
        }
    }
    ServiceWorkerClientData data{
        client,
        type,
        ServiceWorkerClientFrameType::None,
        url,
        URL(),
        frame.pageID(),
        frame.frameID(),
        request.isAppInitiated() ? LastNavigationWasAppInitiated::Yes
                                 : LastNavigationWasAppInitiated::No,
        swServer->advancedPrivacyProtectionsFromClient(registration->key().clientOrigin()),
        false,
        false,
        0,
        WTF::move(ancestors)};
    auto registrationData = registration->data();
    registerClient(ClientOrigin{registration->key().topOrigin(),
                                SecurityOriginData::fromURLWithoutStrictOpaqueness(url)},
                   WTF::move(data), registration->identifier(), String{request.httpUserAgent()},
                   SWServer::IsBeingCreatedClient::Yes);
    // The client to be learns its controller (WebKit's
    // SetServiceWorkerClientIsControlled).
    bool told = false;
    if (auto *documentLoader = DocumentLoader::fromScriptExecutionContextIdentifier(client))
        told = documentLoader->setControllingServiceWorkerRegistration(WTF::move(registrationData));
    else if (RefPtr manager = WorkerScriptLoader::serviceWorkerDataManagerFromIdentifier(client);
             manager && registrationData.activeWorker) {
        manager->setData(WTF::move(*registrationData.activeWorker));
        told = true;
    }
    if (!told) unregisterClient(client);
    return registration;
}

// As WebKit's WebSWServerConnection::createFetchTask: whether a worker takes
// the request. Takes otherwise only if it does.
bool startFetch(SubresourceLoader &loader, Function<void()> &otherwise) {
    RefPtr frame = loader.frame();
    auto &options = loader.options();
    auto &request = loader.request();
    if (!swServer || !frame || !swServer->canHandleScheme(request.url().protocol()) ||
        !frame->settings().serviceWorkersEnabled())
        return false;
    RefPtr<SWServerRegistration> registration;
    if (options.resultingClientIdentifier) registration = control(loader, *frame);
    else if (options.serviceWorkerRegistrationIdentifier &&
             !isPotentialNavigationOrSubresourceRequest(options.destination))
        registration = swServer->getRegistration(*options.serviceWorkerRegistrationIdentifier);
    RefPtr worker = registration ? registration->activeWorker() : nullptr;
    if (!worker) return false;
    bool softUpdate = registration->shouldSoftUpdate(options);
    auto source = worker->getRouterSource(options, request).value_or(worker->defaultRouterSource());
    auto *choice = std::get_if<RouterSourceEnum>(&source);
    if (softUpdate && choice &&
        (*choice == RouterSourceEnum::Network || *choice == RouterSourceEnum::Cache))
        registration->scheduleSoftUpdate(request.isAppInitiated() ? IsAppInitiated::Yes
                                                                  : IsAppInitiated::No);
    if (choice && *choice == RouterSourceEnum::Network) return false;
    if (!choice || *choice == RouterSourceEnum::Cache) {
        fromCache(loader, *registration,
                  choice ? emptyString() : std::get<RouterSourceDict>(source).cacheName,
                  WTF::move(otherwise));
        return true;
    }
    if (worker->hasTimedOutAnyFetchTasks()) return false;
    begin(loader, *worker, *registration, softUpdate,
          *choice == RouterSourceEnum::RaceNetworkAndFetchHandler, WTF::move(otherwise));
    return true;
}

// The request as a fetch event (WebKit's ServiceWorkerFetchTask::startFetch).
void dispatchFetchEvent(FetchIdentifier identifier, Fetch &fetch, ServiceWorkerThreadProxy &proxy) {
    fetch.dispatched = true;
    auto request = fetch.loader->request();
    proxy.setLastNavigationWasAppInitiated(request.isAppInitiated());
    auto referrer = request.httpReferrer();
    FetchOptions options = fetch.loader->options();
    cleanHTTPRequestHeadersForAccessControl(request, fetch.loader->options().httpHeadersToKeep);
    String client = options.mode != FetchOptions::Mode::Navigate && options.clientIdentifier
                        ? options.clientIdentifier->toString()
                        : String();
    String resultingClient = options.resultingClientIdentifier
                                 ? options.resultingClientIdentifier->toString()
                                 : String();
    auto *preload = findPreload(identifier);
    bool preloading = preload && !preload->race;
    RefPtr frame = fetch.navigation ? fetch.loader->frame() : nullptr;
    auto type = frame ? frame->loader().loadType() : FrameLoadType::Standard;
    proxy.startFetch(serverConnection->identifier(), identifier,
                     FetchClient::create(identifier, *fetch.worker, fetch.navigation, type),
                     WTF::move(request), WTF::move(referrer), WTF::move(options), preloading,
                     WTF::move(client), WTF::move(resultingClient));
    if (preloading) tellWorker(*preload);
}

// A navigation the worker has not answered in this time loads as if it had
// not taken it, and the worker stops and takes no more fetches (WebKit's
// ServiceWorkerFetchTask::timeoutTimerFired).
constexpr Seconds navigationTimeout = 70_s;

void timedOut(FetchIdentifier identifier) {
    auto *fetch = findFetch(identifier);
    if (!fetch || fetch->responded || !fetch->worker) return;
    auto worker = *fetch->worker;
    if (RefPtr serverWorker = swServer->workerByID(worker)) {
        serverWorker->setHasTimedOutAnyFetchTasks();
        if (serverWorker->isRunning()) serverWorker->terminate();
    }
    if (auto *proxy = SWContextManager::singleton().serviceWorkerThreadProxy(worker))
        proxy->cancelFetch(serverConnection->identifier(), identifier);
    notHandled(identifier);
}

void begin(SubresourceLoader &loader, SWServerWorker &worker, SWServerRegistration &registration,
           bool softUpdate, bool race, Function<void()> &&otherwise) {
    auto identifier = addFetch(loader, WTF::move(otherwise));
    auto &fetch = *findFetch(identifier);
    fetch.worker = worker.identifier();
    fetch.registration = registration.identifier();
    fetch.softUpdate = softUpdate;
    if (fetch.navigation)
        RunLoop::mainSingleton().dispatchAfter(navigationTimeout,
                                               [identifier] { timedOut(identifier); });
    startPreload(identifier, loader.request(), fetch.navigation,
                 registration.navigationPreloadState(), race);
    worker.whenActivated([identifier](bool activated) {
        auto *fetch = findFetch(identifier);
        if (!fetch || !fetch->worker) return;
        RefPtr worker = activated ? swServer->workerByID(*fetch->worker) : nullptr;
        if (!worker || worker->hasTimedOutAnyFetchTasks()) return notHandled(identifier);
        swServer->runServiceWorkerIfNecessary(
            *fetch->worker, [identifier](SWServerToContextConnection *context) {
                auto *fetch = findFetch(identifier);
                if (!fetch || !fetch->worker) return;
                auto *proxy =
                    context ? SWContextManager::singleton().serviceWorkerThreadProxy(*fetch->worker)
                            : nullptr;
                if (!proxy) return notHandled(identifier);
                dispatchFetchEvent(identifier, *fetch, *proxy);
            });
    });
}

// The worker's thread stopped. Its fetches that it ended told so before;
// those still here it dropped unanswered: they end as WebKit's
// ServiceWorkerFetchTask::contextClosed ends them, after what came before.
void abandonFetches(ServiceWorkerIdentifier worker) {
    Vector<FetchIdentifier> dropped;
    for (auto &[identifier, fetch] : fetches())
        if (fetch->dispatched && fetch->worker == worker) dropped.append(identifier);
    for (auto identifier : dropped)
        deliver(identifier, [identifier] {
            auto *fetch = findFetch(identifier);
            if (!fetch->responded) return notHandled(identifier);
            failed(identifier, ResourceError{"SOS2"_s, 0, fetch->loader->request().url(),
                                             "The service worker stopped"_s});
        });
}

std::optional<FetchIdentifier> fetchOf(ResourceLoader &loader) {
    for (auto &entry : fetches())
        if (static_cast<ResourceLoader *>(entry.value->loader.get()) == &loader) return entry.key;
    return std::nullopt;
}

} // namespace

void installServiceWorkers() {
    static auto &delegate = *new Delegate;
    auto process = Process::identifier();
    swServer = &SWServer::create(delegate, makeUniqueRef<OriginStore>(), true, String(),
                                 PAL::SessionID::defaultSessionID(), false, true, std::nullopt,
                                 ServiceWorkerIsInspectable::No)
                    .leakRef();
    Ref clients = ServerConnection::create(*swServer, ProcessIdentifier::generate());
    serverConnection = clients.ptr();
    swServer->addConnection(WTF::move(clients));
    swServer->addConnection(ServerConnection::create(*swServer, process));
    clientConnection = &ClientConnection::create().leakRef();
    static NeverDestroyed<Provider> provider;
    ServiceWorkerProvider::setSharedProvider(provider.get());
    SWContextManager::singleton().setConnection(adoptRef(*new ContextManagerConnection));
}

bool fetchThroughServiceWorker(SubresourceLoader &loader, Function<void()> &&otherwise) {
    auto &options = loader.options();
    // A worker reads event.preloadResponse's body (WebKit's
    // NetworkResourceLoader::fromNavigationPreloader).
    if (auto preloaded = options.navigationPreloadIdentifier.asOptional()) {
        auto *preload = findPreload(*preloaded);
        if (preload && preload->unreadPreload()) {
            preload->reader = addFetch(loader, WTF::move(otherwise));
            passOn(*preload);
            return true;
        }
    }
    // What an opaque source loads goes to no worker (WebKit's WebLoaderStrategy).
    if (options.serviceWorkersMode == ServiceWorkersMode::None ||
        options.loadedFromOpaqueSource != LoadedFromOpaqueSource::No)
        return false;
    if (startFetch(loader, otherwise)) return true;
    if (options.serviceWorkersMode != ServiceWorkersMode::Only) {
        remember(loader);
        return false;
    }
    fallBack(loader, WTF::move(otherwise));
    return true;
}

bool serviceWorkerMayTakeRedirect(ResourceHandle &handle,
                                  Function<void(ResourceRequest &&)> &&resume) {
    auto &loads = networkLoads();
    auto entry = loads.findIf([&](auto &load) { return load && load->handle() == &handle; });
    if (entry == notFound || !swServer) return false;
    auto loader = loads[entry];
    loads.removeAt(entry);
    // On a later turn: WebCore is still approving the redirect.
    later([loader = WTF::move(loader), resume = WTF::move(resume)]() mutable {
        if (!loader || loader->reachedTerminalState()) return;
        Ref subresource = static_cast<SubresourceLoader &>(*loader);
        Function<void()> otherwise = [loader, resume = WTF::move(resume)]() mutable {
            if (loader) resume(ResourceRequest{loader->request()});
        };
        if (startFetch(subresource, otherwise)) return;
        remember(subresource);
        otherwise();
    });
    return true;
}

void cancelServiceWorkerFetch(ResourceLoader &loader) {
    auto identifier = fetchOf(loader);
    if (!identifier) return;
    auto fetch = takeFetch(*identifier);
    if (fetch->worker) {
        if (auto *proxy = SWContextManager::singleton().serviceWorkerThreadProxy(*fetch->worker))
            proxy->cancelFetch(serverConnection->identifier(), *identifier);
    }
    if (fetch->blob) fetch->blob->stop();
}

void resumeServiceWorkerFetch(ResourceLoader &loader) {
    // On a later turn: WebCore may be resuming the page's other loaders.
    if (auto identifier = fetchOf(loader))
        later([identifier = *identifier] { resume(identifier); });
}

void clearServiceWorkers(const ClientOrigin &origin) {
    if (registrationStore) registrationStore->refresh(origin.topOrigin);
    if (swServer) swServer->clear(origin, [] { });
}

void serviceWorkerNotificationShown(NotificationData &&data) {
    // A tag's newest replaces the origin's older one.
    notifications().removeAllMatching([&](auto &shown) {
        return shown.notificationID == data.notificationID ||
               (!data.tag.isEmpty() && shown.tag == data.tag &&
                shown.originString == data.originString);
    });
    if (notifications().size() >= 64) notifications().removeAt(0);
    notifications().append(WTF::move(data));
}

void serviceWorkerNotificationClosed(const NotificationData &data) {
    auto index = notifications().findIf(
        [&](auto &shown) { return shown.notificationID == data.notificationID; });
    if (index == notFound) return;
    auto closed = WTF::move(notifications()[index]);
    notifications().removeAt(index);
    // A script's close() too, as WPT's notifications/instance-sw.js expects
    // (it notes that only Blink and GeckoView time out there).
    if (swServer)
        swServer->processNotificationEvent(WTF::move(closed), NotificationEventType::Close,
                                           [](bool) { });
}

} // namespace SOS2
