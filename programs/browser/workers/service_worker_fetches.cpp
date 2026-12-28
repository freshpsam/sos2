#include "config.h"
// The fetches that service workers answer (service_workers.cpp).
//
// A navigation, or a worker's script, that falls in a registration's scope
// becomes its active worker's client, and its request goes to the worker as
// a fetch event, as do the requests of the documents and workers it
// controls. What the worker answers reaches the request's loader as the
// network's answer would; what it does not, loads as usual. A navigation's
// preload, and the network's side of a static route's race, load here beside
// the fetch event; a static route to the caches reads them here.
#include "service_workers.h"
#include "service_workers_internal.h"
#include "browser/storage/caches.h"
#include "browser/network/local_site.h"
#include <WebCore/CrossOriginAccessControl.h>
#include <WebCore/CrossOriginEmbedderPolicy.h>
#include <WebCore/DOMCacheEngine.h>
#include <WebCore/Document.h>
#include <WebCore/FetchLoader.h>
#include <WebCore/FetchLoaderClient.h>
#include <WebCore/FormData.h>
#include <WebCore/FrameLoader.h>
#include <WebCore/HTTPHeaderNames.h>
#include <WebCore/LocalFrame.h>
#include <WebCore/LocalFrameInlines.h>
#include <WebCore/NetworkLoadMetrics.h>
#include <WebCore/ResourceHandle.h>
#include <WebCore/ResourceHandleClient.h>
#include <WebCore/SWContextManager.h>
#include <WebCore/SWServerRegistration.h>
#include <WebCore/SWServerToContextConnection.h>
#include <WebCore/SWServerWorker.h>
#include <WebCore/ServiceWorkerFetch.h>
#include <WebCore/ServiceWorkerRoute.h>
#include <WebCore/ServiceWorkerThreadProxy.h>
#include <WebCore/Settings.h>
#include <WebCore/SharedBuffer.h>
#include <WebCore/SubresourceLoader.h>
#include <wtf/Deque.h>
#include <wtf/HashMap.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/RunLoop.h>

namespace SOS2 {
using namespace WebCore;

namespace {
// A request that a worker's fetch event answers, from the event to the
// loader's end (WebKit's ServiceWorkerFetchTask), or that a preload or a
// static route's cache answers.
struct Fetch {
    WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(Fetch);

    // None once a download reads the answer in its stead (takeServiceWorkerFetch).
    RefPtr<SubresourceLoader> loader;
    Function<bool(const SharedBuffer &)> read;
    Function<void(const ResourceError &)> ended;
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
    Deque<Function<void()>> steps;
    // A Blob body, read here (readBlob); the loader goes before its client.
    RefPtr<FetchLoaderClient> blobClient;
    RefPtr<FetchLoader> blob;
};

NeverDestroyed<HashMap<FetchIdentifier, std::unique_ptr<Fetch>>> fetches;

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
NeverDestroyed<HashMap<FetchIdentifier, std::unique_ptr<Preload>>> preloads;

// Its load stops now; it goes on the event loop's next turn, as its handle
// may be calling it.
void dropPreload(FetchIdentifier fetch) {
    auto preload = preloads->take(fetch);
    if (!preload) return;
    preload->stop();
    later([preload = WTF::move(preload)] { });
}

// A fetch ended: so do the preload made for it, unless another fetch reads
// it, and the one it read.
void endPreloadsOf(FetchIdentifier identifier) {
    Vector<FetchIdentifier> ended;
    for (auto &[fetch, preload] : preloads.get())
        if (preload->reader ? *preload->reader == identifier : fetch == identifier)
            ended.append(fetch);
    for (auto fetch : ended) dropPreload(fetch);
}

// The fetch, out of the table, at its end.
std::unique_ptr<Fetch> takeFetch(FetchIdentifier identifier) {
    auto fetch = fetches->take(identifier);
    if (fetch) endPreloadsOf(identifier);
    return fetch;
}

// A race that the worker answered first: the network's side stops.
void endRace(FetchIdentifier identifier) {
    if (auto *preload = preloads->get(identifier); preload && preload->unreadRace())
        dropPreload(identifier);
}

// Kept while it takes a step: the step may end the fetch, and the fetch its
// loader.
Ref<ResourceLoader> loaderOf(Fetch &fetch) { return *fetch.loader; }

void scheduleSoftUpdate(Fetch &fetch) {
    if (!std::exchange(fetch.softUpdate, false) || !fetch.registration) return;
    if (RefPtr registration = swServer->getRegistration(*fetch.registration))
        registration->scheduleSoftUpdate(IsAppInitiated{fetch.loader->request().isAppInitiated()});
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
NeverDestroyed<Vector<WeakPtr<ResourceLoader>>> networkLoads;

// The loads that ended go.
void remember(SubresourceLoader &loader) {
    if (!rematches(loader.options(), false)) return;
    auto &loads = networkLoads.get();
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

bool defers(const Fetch &fetch) {
    return fetch.waiting || (fetch.loader && fetch.loader->defersLoading());
}

// The steps that waited, once the loader is ready for them.
void resume(FetchIdentifier identifier) {
    while (auto *fetch = fetches->get(identifier)) {
        if (defers(*fetch)) return;
        if (fetch->steps.isEmpty()) return;
        fetch->steps.takeFirst()();
    }
}

// A step of the worker's answer: now, unless the loader is not ready for it.
void deliver(FetchIdentifier identifier, Function<void()> &&step) {
    auto *fetch = fetches->get(identifier);
    if (!fetch) return;
    if (!fetch->steps.isEmpty() || defers(*fetch)) return fetch->steps.append(WTF::move(step));
    step();
}

void notHandled(FetchIdentifier identifier) {
    auto *fetch = fetches->get(identifier);
    if (!fetch) return;
    scheduleSoftUpdate(*fetch);
    fetch->worker = std::nullopt;
    // A raced request takes the network's answer (WebKit's didNotHandle).
    if (auto *preload = preloads->get(identifier); preload && preload->unreadRace()) {
        preload->reader = identifier;
        return passOn(*preload);
    }
    // The request loads as usual, whatever else waited.
    fetch->steps.clear();
    fetch->steps.append([identifier] {
        auto fetch = takeFetch(identifier);
        fallBack(*fetch->loader, WTF::move(fetch->otherwise));
    });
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
    auto *fetch = fetches->get(identifier);
    if (!fetch) return;
    scheduleSoftUpdate(*fetch);
    fetch->responded = true;
    fetch->waiting = true;
    loaderOf(*fetch)->didReceiveResponse(WTF::move(response), [identifier] {
        if (auto *fetch = fetches->get(identifier)) {
            fetch->waiting = false;
            resume(identifier);
        }
    });
}

void cancelFetch(ServiceWorkerIdentifier worker, FetchIdentifier fetch) {
    if (auto *proxy = SWContextManager::singleton().serviceWorkerThreadProxy(worker))
        proxy->cancelFetch(connectionIdentifier(), fetch);
}

// Nothing waits for the answer any more.
void abandon(FetchIdentifier identifier) {
    auto fetch = takeFetch(identifier);
    if (fetch->worker) cancelFetch(*fetch->worker, identifier);
    if (fetch->blob) fetch->blob->stop();
}

void receive(FetchIdentifier identifier, const SharedBuffer &data) {
    auto *fetch = fetches->get(identifier);
    if (!fetch) return;
    if (fetch->loader) loaderOf(*fetch)->didReceiveData(data, data.size(), DataPayloadBytes);
    else if (!fetch->read(data)) abandon(identifier);
}

// The fetch ends on the worker's side too, if its body was a Blob read here.
void endBlobRead(FetchIdentifier identifier, Fetch &fetch) {
    if (fetch.blob && fetch.worker)
        SWContextManager::singleton().removeFetch(*fetch.worker, connectionIdentifier(),
                                                  identifier, fetch.navigation);
}

void finished(FetchIdentifier identifier, const NetworkLoadMetrics &metrics) {
    auto fetch = takeFetch(identifier);
    if (!fetch) return;
    endBlobRead(identifier, *fetch);
    if (fetch->loader) loaderOf(*fetch)->didFinishLoading(metrics);
    else fetch->ended({});
}

void failed(FetchIdentifier identifier, const ResourceError &error) {
    auto fetch = takeFetch(identifier);
    if (!fetch) return;
    scheduleSoftUpdate(*fetch);
    endBlobRead(identifier, *fetch);
    if (fetch->loader) loaderOf(*fetch)->didFail(error);
    else fetch->ended(error);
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
    auto *fetch = fetches->get(identifier);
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
            if (auto *fetch = fetches->get(identifier)) cancelServiceWorkerFetch(*fetch->loader);
        });
}

// The fetch event learns of the preload's response, or of its failure, once
// it is dispatched with it (WebKit's sendNavigationPreloadUpdate).
void tellWorker(Preload &preload) {
    auto *fetch = fetches->get(preload.fetch);
    if (preload.told || preload.race || !fetch || !fetch->dispatched || !fetch->worker) return;
    auto *proxy = SWContextManager::singleton().serviceWorkerThreadProxy(*fetch->worker);
    if (!proxy || (preload.response.isNull() && preload.error.isNull())) return;
    preload.told = true;
    if (!preload.response.isNull())
        proxy->navigationPreloadIsReady(connectionIdentifier(), preload.fetch,
                                        ResourceResponse{preload.response});
    else
        proxy->navigationPreloadFailed(connectionIdentifier(), preload.fetch,
                                       ResourceError{preload.error});
}

// The preload's response, or its failure before one. Raced, an OK response
// that comes before the worker's answers the request in its stead; any other
// leaves it to the worker (WebKit's preloadResponseIsReady).
void arrived(Preload &preload) {
    auto *fetch = fetches->get(preload.fetch);
    if (!preload.unreadRace() || !fetch) {
        tellWorker(preload);
        return passOn(preload);
    }
    // The worker's answer may wait in steps for a loader that defers.
    if (fetch->responded || !fetch->steps.isEmpty() || !preload.error.isNull() ||
        !preload.response.isSuccessful())
        return dropPreload(preload.fetch);
    if (fetch->worker && fetch->dispatched) cancelFetch(*fetch->worker, preload.fetch);
    fetch->worker = std::nullopt;
    preload.reader = preload.fetch;
    passOn(preload);
}

// What the preload has goes on to its reader, as the network's answer would;
// a redirect is followed by the request it was made for, and is a response
// to the worker (WebKit's processPreloadResponse and fromNavigationPreloader).
void passOn(Preload &preload) {
    if (!preload.reader || preload.ended || preloads->get(preload.fetch) != &preload) return;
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
    auto *fetch = fetches->get(identifier);
    auto *preload = preloads->get(identifier);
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
            if (auto *entry = fetches->get(fetch); entry && entry->worker == worker)
                deliver(fetch, WTF::move(step));
        });
    }

    // The last: the fetch also ends on the worker's side.
    void end(Function<void()> &&step) {
        send(WTF::move(step));
        callOnMainThread([fetch = fetch, worker = worker, navigation = navigation] {
            SWContextManager::singleton().removeFetch(worker, connectionIdentifier(), fetch,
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
    auto *fetch = fetches->get(identifier);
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
    fetches->add(identifier, WTF::move(fetch));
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
            auto *fetch = fetches->get(identifier);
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
    preloads->add(identifier, makeUnique<Preload>(identifier, race)).iterator->value->start(
        WTF::move(copy));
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
    if (options.resultingClientIdentifier) registration = controlClient(loader, *frame);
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
        registration->scheduleSoftUpdate(IsAppInitiated{request.isAppInitiated()});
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
    auto *preload = preloads->get(identifier);
    bool preloading = preload && !preload->race;
    RefPtr frame = fetch.navigation ? fetch.loader->frame() : nullptr;
    auto type = frame ? frame->loader().loadType() : FrameLoadType::Standard;
    proxy.startFetch(connectionIdentifier(), identifier,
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
    auto *fetch = fetches->get(identifier);
    if (!fetch || fetch->responded || !fetch->worker) return;
    auto worker = *fetch->worker;
    if (RefPtr serverWorker = swServer->workerByID(worker)) {
        serverWorker->setHasTimedOutAnyFetchTasks();
        if (serverWorker->isRunning()) serverWorker->terminate();
    }
    cancelFetch(worker, identifier);
    notHandled(identifier);
}

void begin(SubresourceLoader &loader, SWServerWorker &worker, SWServerRegistration &registration,
           bool softUpdate, bool race, Function<void()> &&otherwise) {
    auto identifier = addFetch(loader, WTF::move(otherwise));
    auto &fetch = *fetches->get(identifier);
    fetch.worker = worker.identifier();
    fetch.registration = registration.identifier();
    fetch.softUpdate = softUpdate;
    if (fetch.navigation)
        RunLoop::mainSingleton().dispatchAfter(navigationTimeout,
                                               [identifier] { timedOut(identifier); });
    startPreload(identifier, loader.request(), fetch.navigation,
                 registration.navigationPreloadState(), race);
    worker.whenActivated([identifier](bool activated) {
        auto *fetch = fetches->get(identifier);
        if (!fetch || !fetch->worker) return;
        RefPtr worker = activated ? swServer->workerByID(*fetch->worker) : nullptr;
        if (!worker || worker->hasTimedOutAnyFetchTasks()) return notHandled(identifier);
        swServer->runServiceWorkerIfNecessary(
            *fetch->worker, [identifier](SWServerToContextConnection *context) {
                auto *fetch = fetches->get(identifier);
                if (!fetch || !fetch->worker) return;
                auto *proxy =
                    context ? SWContextManager::singleton().serviceWorkerThreadProxy(*fetch->worker)
                            : nullptr;
                if (!proxy) return notHandled(identifier);
                dispatchFetchEvent(identifier, *fetch, *proxy);
            });
    });
}

std::optional<FetchIdentifier> fetchOf(ResourceLoader &loader) {
    for (auto &entry : fetches.get())
        if (static_cast<ResourceLoader *>(entry.value->loader.get()) == &loader) return entry.key;
    return std::nullopt;
}
}

void abandonFetches(ServiceWorkerIdentifier worker) {
    Vector<FetchIdentifier> dropped;
    for (auto &[identifier, fetch] : fetches.get())
        if (fetch->dispatched && fetch->worker == worker) dropped.append(identifier);
    for (auto identifier : dropped)
        deliver(identifier, [identifier] {
            auto *fetch = fetches->get(identifier);
            if (!fetch->responded) return notHandled(identifier);
            failed(identifier, ResourceError{"SOS2"_s, 0,
                                             fetch->loader ? fetch->loader->request().url() : URL(),
                                             "The service worker stopped"_s});
        });
}

bool fetchThroughServiceWorker(SubresourceLoader &loader, Function<void()> &&otherwise) {
    auto &options = loader.options();
    // A worker reads event.preloadResponse's body (WebKit's
    // NetworkResourceLoader::fromNavigationPreloader).
    if (auto preloaded = options.navigationPreloadIdentifier.asOptional()) {
        auto *preload = preloads->get(*preloaded);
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
    auto &loads = networkLoads.get();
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
    if (identifier) abandon(*identifier);
}

bool takeServiceWorkerFetch(ResourceLoader &loader, Function<bool(const SharedBuffer &)> &&read,
                            Function<void(const ResourceError &)> &&ended) {
    auto identifier = fetchOf(loader);
    if (!identifier) return false;
    auto &fetch = *fetches->get(*identifier);
    fetch.loader = nullptr;
    fetch.read = WTF::move(read);
    fetch.ended = WTF::move(ended);
    return true;
}

void resumeServiceWorkerFetch(ResourceLoader &loader) {
    // On a later turn: WebCore may be resuming the page's other loaders.
    if (auto identifier = fetchOf(loader))
        later([identifier = *identifier] { resume(identifier); });
}
}
