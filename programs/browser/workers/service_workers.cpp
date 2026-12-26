#include "config.h"
// Service workers in the page's own process. WebKit keeps their registrations
// and decides what they control in its network process (WebCore's SWServer),
// and runs them in a web process of their own; here each page process has an
// SWServer of its own, and runs its workers on threads of their own, each
// with a page that shows nothing, as shared_workers.cpp runs shared workers.
// The registrations are files (service_worker_registrations.cpp), and what the
// workers answer goes to its loaders in service_worker_fetches.cpp. A
// registration's notifications are kept here, for this process's pages and
// workers. Push and background fetch are not offered.
#include "service_workers.h"
#include "service_workers_internal.h"
#include "browser/desktop.h"
#include "browser/storage/caches.h"
#include "browser/network/local_site.h"
#include "notifications.h"
#include "shared_workers.h"
#include <WebCore/BackgroundFetchInformation.h>
#include <WebCore/BackgroundFetchRecordLoader.h>
#include <WebCore/BackgroundFetchRequest.h>
#include <WebCore/BackgroundFetchStore.h>
#include <WebCore/ContentSecurityPolicyResponseHeaders.h>
#include <WebCore/CookieChangeSubscription.h>
#include <WebCore/CrossOriginEmbedderPolicy.h>
#include <WebCore/Document.h>
#include <WebCore/DocumentLoader.h>
#include <WebCore/DocumentPage.h>
#include <WebCore/EventLoop.h>
#include <WebCore/FocusController.h>
#include <WebCore/FrameDestructionObserverInlines.h>
#include <WebCore/FrameLoader.h>
#include <WebCore/HTTPHeaderNames.h>
#include <WebCore/LocalFrame.h>
#include <WebCore/LocalFrameInlines.h>
#include <WebCore/MessageWithMessagePorts.h>
#include <WebCore/NavigationScheduler.h>
#include <WebCore/NetworkLoadMetrics.h>
#include <WebCore/NotificationData.h>
#include <WebCore/NotificationEventType.h>
#include <WebCore/NotificationPayload.h>
#include <WebCore/Page.h>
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
#include <WebCore/ServiceWorkerJob.h>
#include <WebCore/ServiceWorkerJobData.h>
#include <WebCore/ServiceWorkerProvider.h>
#include <WebCore/ServiceWorkerRoute.h>
#include <WebCore/ServiceWorkerThreadProxy.h>
#include <WebCore/SharedBuffer.h>
#include <WebCore/Site.h>
#include <WebCore/SubresourceLoader.h>
#include <WebCore/TextResourceDecoder.h>
#include <WebCore/WorkerFetchResult.h>
#include <WebCore/WorkerScriptLoader.h>
#include <pal/SessionID.h>
#include <pal/text/TextEncoding.h>
#include <wtf/HashMap.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/text/StringBuilder.h>

namespace SOS2 {

using namespace WebCore;

SWServer *swServer;

namespace {

struct Clients;
class ServerConnection;

// The server's connection for the process's documents and workers: their
// jobs and calls, and what the server tells them (WebKit's
// WebSWServerConnection).
ServerConnection *serverConnection;
Clients *clientConnection;

// The registrations' notifications shown and not closed, oldest first, as
// getNotifications() lists them: this process's only.
NeverDestroyed<Vector<NotificationData>> notifications;

// The origins that have registrations, which WebKit keeps for its website
// data API: nothing asks here.
class OriginStore final : public SWOriginStore {
    void importComplete() final { }

    void addToStore(const SecurityOriginData &) final { }

    void removeFromStore(const SecurityOriginData &) final { }

    void clearStore() final { }
};

// Background fetch is not offered (see ClientConnection): the server still
// tells its store when a registration goes.
class BackgroundFetches final : public BackgroundFetchStore {
    void clearAllFetches(const ServiceWorkerRegistrationKey &,
                         CompletionHandler<void()> &&done) final {
        done();
    }

    void initializeFetches(const ServiceWorkerRegistrationKey &,
                           CompletionHandler<void()> &&) final { }

    void clearFetch(const ServiceWorkerRegistrationKey &, const String &,
                    CompletionHandler<void()> &&) final { }

    void storeFetch(const ServiceWorkerRegistrationKey &, const String &, uint64_t, uint64_t,
                    std::optional<size_t>, Vector<uint8_t> &&,
                    CompletionHandler<void(StoreResult)> &&) final { }

    void storeFetchResponseBodyChunk(const ServiceWorkerRegistrationKey &, const String &, size_t,
                                     const SharedBuffer &,
                                     CompletionHandler<void(StoreResult)> &&) final { }

    void retrieveResponseBody(const ServiceWorkerRegistrationKey &, const String &, size_t,
                              RetrieveRecordResponseBodyCallback &&) final { }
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

// What the server tells the process's documents and workers, for its
// connections to pass on.
struct Clients : SWClientConnection {
    using SWClientConnection::fireUpdateFoundEvent;
    using SWClientConnection::jobRejectedInServer;
    using SWClientConnection::notifyClientsOfControllerChange;
    using SWClientConnection::postMessageToServiceWorkerClient;
    using SWClientConnection::registrationJobResolvedInServer;
    using SWClientConnection::setRegistrationLastUpdateTime;
    using SWClientConnection::setRegistrationUpdateViaCache;
    using SWClientConnection::startScriptFetchForServer;
    using SWClientConnection::updateRegistrationState;
    using SWClientConnection::updateWorkerState;
};

NeverDestroyed<HashMap<ScriptExecutionContextIdentifier, ClientOrigin>> clientOrigins;

// A WindowClient.navigate() whose navigation started: it is answered when the
// frame's next document registers (registerClient).
struct Navigation {
    WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(Navigation);

    ScriptExecutionContextIdentifier client;
    ServiceWorkerIdentifier worker;
    SWContextManager::Connection::NavigateCallback done;
};

NeverDestroyed<HashMap<FrameIdentifier, std::unique_ptr<Navigation>>> navigations;

// As WebKit's WebSWServerConnection::registerServiceWorkerClientInternal: a
// document or worker, or one about to be (creating).
void registerClient(ClientOrigin &&origin, ServiceWorkerClientData &&data,
                    std::optional<ServiceWorkerRegistrationIdentifier> controller,
                    String &&userAgent, SWServer::IsBeingCreatedClient creating) {
    // A sandboxed document is no client.
    if (data.url.protocolIsInHTTPFamily() &&
        origin.clientOrigin != SecurityOriginData::fromURLWithoutStrictOpaqueness(data.url))
        return;
    if (origin.clientOrigin.isNull()) return;
    clientOrigins->set(data.identifier, origin);
    if (creating == SWServer::IsBeingCreatedClient::No) {
        for (auto &pending : swServer->releaseServiceWorkerClientPendingMessage(data.identifier))
            clientConnection->postMessageToServiceWorkerClient(
                data.identifier, WTF::move(pending.message), WTF::move(pending.sourceData),
                pending.sourceOrigin);
        // The document that a worker's navigate() brought: it answers with
        // it if it is the worker's origin's.
        auto *navigated = data.frameIdentifier ? navigations->get(*data.frameIdentifier) : nullptr;
        if (navigated && navigated->client != data.identifier &&
            data.type == ServiceWorkerClientType::Window) {
            auto navigation = navigations->take(*data.frameIdentifier);
            RefPtr worker = swServer->workerByID(navigation->worker);
            if (worker && worker->origin() == origin)
                navigation->done(std::optional<ServiceWorkerClientData>{data});
            else navigation->done(std::optional<ServiceWorkerClientData>{});
        }
    }
    swServer->registerServiceWorkerClient(WTF::move(origin), WTF::move(data), controller,
                                          WTF::move(userAgent), creating);
}

void unregisterClient(ScriptExecutionContextIdentifier client) {
    if (auto origin = clientOrigins->takeOptional(client))
        swServer->unregisterServiceWorkerClient(*origin, client);
}

// A client to be learns its controller (WebKit's
// SetServiceWorkerClientIsControlled), while it loads.
bool tellController(ScriptExecutionContextIdentifier client,
                    const SWServerRegistration &registration) {
    auto data = registration.data();
    if (auto *loader = DocumentLoader::fromScriptExecutionContextIdentifier(client))
        return loader->setControllingServiceWorkerRegistration(WTF::move(data));
    RefPtr manager = WorkerScriptLoader::serviceWorkerDataManagerFromIdentifier(client);
    if (!manager || !data.activeWorker) return false;
    manager->setData(WTF::move(*data.activeWorker));
    return true;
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

    void updateBackgroundFetchRegistration(const BackgroundFetchInformation &) final { }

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

// The process's documents and workers, connected to the server as WebKit's
// WebSWClientConnection connects a web process to its network process: what
// they ask reaches the server on a later turn, in order.
class ClientConnection final : public Clients {
public:
    static Ref<ClientConnection> create() { return adoptRef(*new ClientConnection); }

private:
    void matchRegistration(SecurityOriginData &&topOrigin, const URL &url,
                           RegistrationCallback &&done) final {
        later([topOrigin = WTF::move(topOrigin), url = URL{url}, done = WTF::move(done)]() mutable {
            refreshRegistrations(topOrigin);
            serverConnection->doRegistrationMatching(topOrigin, url, WTF::move(done));
        });
    }

    void getRegistrations(SecurityOriginData &&topOrigin, const URL &url,
                          GetRegistrationsCallback &&done) final {
        later([topOrigin = WTF::move(topOrigin), url = URL{url}, done = WTF::move(done)]() mutable {
            refreshRegistrations(topOrigin);
            swServer->getRegistrations(topOrigin, url, WTF::move(done));
        });
    }

    void whenRegistrationReady(const SecurityOriginData &topOrigin, const URL &url,
                               WhenRegistrationReadyCallback &&done) final {
        later([topOrigin, url = URL{url}, done = WTF::move(done)]() mutable {
            refreshRegistrations(topOrigin);
            serverConnection->whenRegistrationReady(
                topOrigin, url, [done = WTF::move(done)](auto &&data) mutable {
                    if (data) done(WTF::move(*data));
                });
        });
    }

    void addServiceWorkerRegistrationInServer(
        ServiceWorkerRegistrationIdentifier registration) final {
        later([registration] {
            serverConnection->addServiceWorkerRegistrationInServer(registration);
        });
    }

    void removeServiceWorkerRegistrationInServer(
        ServiceWorkerRegistrationIdentifier registration) final {
        later([registration] {
            serverConnection->removeServiceWorkerRegistrationInServer(registration);
        });
    }

    // As WebKit's WebSWServerConnection::scheduleUnregisterJobInServer.
    void scheduleUnregisterJobInServer(
        ServiceWorkerRegistrationIdentifier registration, ServiceWorkerOrClientIdentifier source,
        CompletionHandler<void(ExceptionOr<bool> &&)> &&done) final {
        later([registration, source, done = WTF::move(done)]() mutable {
            RefPtr serverRegistration = swServer->getRegistration(registration);
            if (!serverRegistration) return done(false);
            auto url = WTF::switchOn(
                source,
                [](ScriptExecutionContextIdentifier client) {
                    auto origin = clientOrigins->getOptional(client);
                    auto data =
                        origin ? swServer->serviceWorkerClientWithOriginByID(*origin, client)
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
            swServer->scheduleUnregisterJob({serverConnection->identifier(), job},
                                            *serverRegistration, source, WTF::move(url));
        });
    }

    void registerServiceWorkerInServer(ServiceWorkerIdentifier worker) final {
        later([worker] { serverConnection->registerServiceWorkerInServer(worker); });
    }

    void unregisterServiceWorkerInServer(ServiceWorkerIdentifier worker) final {
        later([worker] { serverConnection->unregisterServiceWorkerInServer(worker); });
    }

    void didResolveRegistrationPromise(const ServiceWorkerRegistrationKey &key) final {
        later([key = ServiceWorkerRegistrationKey{key}] {
            serverConnection->didResolveRegistrationPromise(key);
        });
    }

    // As WebKit's WebSWServerConnection::postMessageToServiceWorker.
    void postMessageToServiceWorker(ServiceWorkerIdentifier destination,
                                    MessageWithMessagePorts &&message,
                                    const ServiceWorkerOrClientIdentifier &source) final {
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
                destination,
                [destination, message = WTF::move(message),
                 data = WTF::move(*data)](SWServerToContextConnection *context) mutable {
                    if (!context) return;
                    if (auto *proxy =
                            SWContextManager::singleton().serviceWorkerThreadProxy(destination))
                        proxy->fireMessageEvent(WTF::move(message), WTF::move(data));
                });
        });
    }

    SWServerConnectionIdentifier serverConnectionIdentifier() const final {
        return serverConnection->identifier();
    }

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

    void finishFetchingScriptInServer(const ServiceWorkerJobDataIdentifier &job,
                                      ServiceWorkerRegistrationKey &&key,
                                      WorkerFetchResult &&result) final {
        later([job, key = WTF::move(key), result = WTF::move(result)]() mutable {
            serverConnection->finishFetchingScriptInServer(job, key, WTF::move(result));
        });
    }

    void scheduleJobInServer(const ServiceWorkerJobData &data) final {
        later([data = ServiceWorkerJobData{data}]() mutable {
            if (data.scopeURL.isNull())
                return clientConnection->jobRejectedInServer(
                    data.identifier().jobIdentifier,
                    ExceptionData{ExceptionCode::InvalidStateError, "Scope URL is empty"_s});
            refreshRegistrations(data.topOrigin);
            swServer->scheduleJob(WTF::move(data));
        });
    }

    void getNotifications(const URL &scope, const String &tag,
                          GetNotificationsCallback &&done) final {
        Vector<NotificationData> found;
        for (auto &shown : notifications.get())
            if (shown.serviceWorkerRegistrationURL == scope && (tag.isEmpty() || shown.tag == tag))
                found.append(shown);
        later([found = WTF::move(found), done = WTF::move(done)]() mutable {
            done(WTF::move(found));
        });
    }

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

    // The server checks them at once.
    Ref<AddRoutePromise> addRoutes(ServiceWorkerRegistrationIdentifier registration,
                                   Vector<ServiceWorkerRoute> &&routes) final {
        Expected<void, ExceptionData> result;
        swServer->addRoutes(
            registration, WTF::move(routes),
            [&](Expected<void, ExceptionData> &&value) { result = WTF::move(value); });
        return AddRoutePromise::createAndSettle(WTF::move(result));
    }

    // Push, background fetch and the cookie store's subscriptions are off in
    // the settings (PushAPIEnabled, BackgroundFetchAPIEnabled,
    // CookieStoreManagerEnabled): no script reaches these.
    void subscribeToPushService(ServiceWorkerRegistrationIdentifier, const Vector<uint8_t> &,
                                SubscribeToPushServiceCallback &&) final { }

    void unsubscribeFromPushService(ServiceWorkerRegistrationIdentifier, PushSubscriptionIdentifier,
                                    UnsubscribeFromPushServiceCallback &&) final { }

    void getPushSubscription(ServiceWorkerRegistrationIdentifier,
                             GetPushSubscriptionCallback &&) final { }

    void getPushPermissionState(ServiceWorkerRegistrationIdentifier,
                                GetPushPermissionStateCallback &&) final { }

    void startBackgroundFetch(ServiceWorkerRegistrationIdentifier, const String &,
                              Vector<BackgroundFetchRequest> &&, BackgroundFetchOptions &&,
                              ExceptionOrBackgroundFetchInformationCallback &&) final { }

    void backgroundFetchInformation(ServiceWorkerRegistrationIdentifier, const String &,
                                    ExceptionOrBackgroundFetchInformationCallback &&) final { }

    void backgroundFetchIdentifiers(ServiceWorkerRegistrationIdentifier,
                                    BackgroundFetchIdentifiersCallback &&) final { }

    void abortBackgroundFetch(ServiceWorkerRegistrationIdentifier, const String &,
                              AbortBackgroundFetchCallback &&) final { }

    void matchBackgroundFetch(ServiceWorkerRegistrationIdentifier, const String &,
                              RetrieveRecordsOptions &&, MatchBackgroundFetchCallback &&) final { }

    void retrieveRecordResponse(BackgroundFetchRecordIdentifier,
                                RetrieveRecordResponseCallback &&) final { }

    void retrieveRecordResponseBody(BackgroundFetchRecordIdentifier,
                                    RetrieveRecordResponseBodyCallback &&) final { }

    void addCookieChangeSubscriptions(ServiceWorkerRegistrationIdentifier,
                                      Vector<CookieChangeSubscription> &&,
                                      ExceptionOrVoidCallback &&) final { }

    void removeCookieChangeSubscriptions(ServiceWorkerRegistrationIdentifier,
                                         Vector<CookieChangeSubscription> &&,
                                         ExceptionOrVoidCallback &&) final { }

    void cookieChangeSubscriptions(ServiceWorkerRegistrationIdentifier,
                                   ExceptionOrCookieChangeSubscriptionsCallback &&) final { }
};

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

NeverDestroyed<Vector<Ref<ContextConnection>>> contextConnections;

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

    // Push and background fetch are not offered (see ClientConnection).
    void firePushEvent(
        ServiceWorkerIdentifier, const std::optional<Vector<uint8_t>> &,
        std::optional<NotificationPayload> &&,
        CompletionHandler<void(bool, std::optional<NotificationPayload> &&)> &&) final { }

    void fireBackgroundFetchEvent(ServiceWorkerIdentifier, const BackgroundFetchInformation &,
                                  CompletionHandler<void(bool)> &&) final { }

    void fireBackgroundFetchClickEvent(ServiceWorkerIdentifier, const BackgroundFetchInformation &,
                                       CompletionHandler<void(bool)> &&) final { }

    ProcessIdentifier webProcessIdentifier() const final { return Process::identifier(); }

    // Clients.openWindow() asks ContextManagerConnection.
    void openWindow(ServiceWorkerIdentifier, const URL &, OpenWindowCallback &&) final { }

    // The server has removed it: its workers stop, and it goes once this call
    // returns.
    void connectionIsNoLongerNeeded() final {
        for (auto worker : std::exchange(workers, {}))
            SWContextManager::singleton().terminateWorker(
                worker, SWContextManager::workerTerminationTimeout, nullptr);
        later([connection = Ref{*this}] {
            contextConnections->removeFirstMatching(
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
            if (auto older = navigations->take(frame))
                older->done(std::optional<ServiceWorkerClientData>{});
            navigations->add(frame,
                             makeUnique<Navigation>(Navigation{client, worker, WTF::move(done)}));
        });
}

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
            if (RefPtr serverWorker = swServer->workerByID(worker);
                serverWorker && serverWorker->state() == ServiceWorkerState::Activated)
                workerActivated(*serverWorker);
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

    // A new page of the desktop's, in a process of its own: no client here.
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

class Delegate final : public SWServerDelegate, public CanMakeCheckedPtr<Delegate> {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(Delegate);
    WTF_OVERRIDE_DELETE_FOR_CHECKED_PTR(Delegate);
    OVERRIDE_ABSTRACT_CAN_MAKE_CHECKEDPTR(CanMakeCheckedPtr);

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
            contextConnections->append(connection);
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
                                          CompletionHandler<void(bool)> &&) final { }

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
        return makeRegistrationStore();
    }
};

} // namespace

SWServerConnectionIdentifier connectionIdentifier() { return serverConnection->identifier(); }

RefPtr<SWServerRegistration> controlClient(SubresourceLoader &loader, LocalFrame &frame) {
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
    refreshRegistrations(topOrigin);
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
        LastNavigationWasAppInitiated{request.isAppInitiated()},
        swServer->advancedPrivacyProtectionsFromClient(registration->key().clientOrigin()),
        false,
        false,
        0,
        WTF::move(ancestors)};
    registerClient(ClientOrigin{registration->key().topOrigin(),
                                SecurityOriginData::fromURLWithoutStrictOpaqueness(url)},
                   WTF::move(data), registration->identifier(), String{request.httpUserAgent()},
                   SWServer::IsBeingCreatedClient::Yes);
    if (!tellController(client, *registration)) unregisterClient(client);
    else if (RefPtr worker = registration->activeWorker();
             worker && worker->state() == ServiceWorkerState::Activating)
        worker->whenActivated([client, identifier = registration->identifier()](bool) {
            if (RefPtr registration = swServer->getRegistration(identifier))
                tellController(client, *registration);
        });
    return registration;
}

void dropNotifications(const URL &scope) {
    notifications->removeAllMatching(
        [&](auto &shown) { return shown.serviceWorkerRegistrationURL == scope; });
}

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

void clearServiceWorkers(const ClientOrigin &origin) {
    if (!swServer) return;
    refreshRegistrations(origin.topOrigin);
    swServer->clear(origin, [] { });
}

void serviceWorkerNotificationShown(NotificationData &&data) {
    // A tag's newest replaces the origin's older one.
    notifications->removeAllMatching([&](auto &shown) {
        return shown.notificationID == data.notificationID ||
               (!data.tag.isEmpty() && shown.tag == data.tag &&
                shown.originString == data.originString);
    });
    if (notifications->size() >= 64) notifications->removeAt(0);
    notifications->append(WTF::move(data));
}

void serviceWorkerNotificationClosed(const NotificationData &data) {
    auto index = notifications->findIf(
        [&](auto &shown) { return shown.notificationID == data.notificationID; });
    if (index == notFound) return;
    auto closed = WTF::move(notifications->at(index));
    notifications->removeAt(index);
    // A script's close() too, as WPT's notifications/instance-sw.js expects
    // (it notes that only Blink and GeckoView time out there).
    if (swServer)
        swServer->processNotificationEvent(WTF::move(closed), NotificationEventType::Close,
                                           [](bool) { });
}

} // namespace SOS2
