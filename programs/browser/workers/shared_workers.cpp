#include "config.h"
// Shared workers in the page's own process. WebKit runs them in a worker
// process that its network process starts and connects
// (NetworkProcess/SharedWorker/WebSharedWorkerServer.cpp); here the same steps
// run without the processes. The first SharedWorker object for a script,
// origin and name fetches the script through its own document; the worker then
// runs on a thread of its own, with a page of its own that shows nothing, and
// each object's port reaches it in a connect event. A worker ends when its last
// object goes or when it closes itself.
//
// BroadcastChannel, which WebKit's network process routes among processes
// (NetworkBroadcastChannelRegistry), reaches the channels of this process: the
// card's windows (window.h), their frames and workers. Another desktop
// page's are in another process and get nothing.
#include "shared_workers.h"
#include "browser/navigation.h"
#include "browser/settings.h"
#include "browser/storage/caches.h"
#include "browser/network/network.h"
#include "notifications.h"
#include "browser/storage/storage.h"
#include <WebCore/BroadcastChannel.h>
#include <WebCore/BroadcastChannelRegistry.h>
#include <WebCore/ClientOrigin.h>
#include <WebCore/EmptyClients.h>
#include <WebCore/Page.h>
#include <WebCore/PageConfiguration.h>
#include <WebCore/PageIdentifier.h>
#include <WebCore/PartitionedSecurityOrigin.h>
#include <WebCore/ResourceError.h>
#include <WebCore/SerializedScriptValue.h>
#include <WebCore/ScriptExecutionContextIdentifier.h>
#include <WebCore/Settings.h>
#include <WebCore/SharedWorkerContextManager.h>
#include <WebCore/SharedWorkerKey.h>
#include <WebCore/SharedWorkerObjectConnection.h>
#include <WebCore/SharedWorkerProvider.h>
#include <WebCore/SharedWorkerThread.h>
#include <WebCore/SharedWorkerThreadProxy.h>
#include <WebCore/ThreadBudgetSOS2.h>
#include <WebCore/WorkerFetchResult.h>
#include <WebCore/WorkerInitializationData.h>
#include <WebCore/WorkerOptions.h>
#include <pal/SessionID.h>
#include <wtf/CallbackAggregator.h>
#include <wtf/HashMap.h>
#include <wtf/HashSet.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/RunLoop.h>

namespace SOS2 {
using namespace WebCore;

namespace {

struct Worker {
    WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(Worker);

    explicit Worker(const WorkerOptions &options) : options(options) { }

    SharedWorkerIdentifier identifier{SharedWorkerIdentifier::generate()};
    WorkerOptions options;
    // The objects connected, each with the port its connect event carries.
    Vector<std::pair<SharedWorkerObjectIdentifier, TransferredMessagePort>> objects;
    // Those in the back/forward cache: while all are, the worker is suspended.
    HashSet<SharedWorkerObjectIdentifier> suspended;
    bool allSuspended() const { return suspended.size() == objects.size(); }
    // Its script fetched and its thread started.
    bool running = false;
};

// The workers' side: WebCore's SharedWorkerContextManager runs them.
class Context final : public SharedWorkerContextManager::Connection, public RefCounted<Context> {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(Context);

public:
    void ref() const final { RefCounted::ref(); }

    void deref() const final { RefCounted::deref(); }

    using Connection::postConnectEvent;
    using Connection::resumeSharedWorker;
    using Connection::suspendSharedWorker;
    using Connection::terminateSharedWorker;

private:
    void establishConnection(CompletionHandler<void()> &&done) final { done(); }

    void postErrorToWorkerObject(SharedWorkerIdentifier, const String &message, int line,
                                 int column, const String &sourceURL, bool isErrorEvent) final;
    void sharedWorkerTerminated(SharedWorkerIdentifier) final;
};

Context &context() {
    static Context &context = adoptRef(*new Context).leakRef();
    return context;
}

// The objects' side: what WebKit's WebSharedWorkerServer keeps.
class Workers final : public SharedWorkerObjectConnection {
public:
    static Workers &singleton() {
        static Workers &workers = adoptRef(*new Workers).leakRef();
        return workers;
    }

    void requestSharedWorker(const SharedWorkerKey &key, SharedWorkerObjectIdentifier object,
                             TransferredMessagePort &&port, const WorkerOptions &options) final {
        auto &worker =
            *workers.ensure(key, [&] { return makeUnique<Worker>(options); }).iterator->value;
        // The worker of this script and name runs as another type of script
        // or with other credentials.
        if (worker.options.type != options.type ||
            worker.options.credentials != options.credentials) {
            notifyWorkerObjectOfLoadCompletion(object,
                                               ResourceError{ResourceError::Type::AccessControl});
            return;
        }
        bool wasSuspended = worker.allSuspended();
        worker.objects.append({object, port});
        if (worker.objects.size() > 1) {
            if (worker.running) {
                if (wasSuspended) context().resumeSharedWorker(worker.identifier);
                notifyWorkerObjectOfLoadCompletion(object, {});
                context().postConnectEvent(worker.identifier, WTF::move(port),
                                           key.origin.clientOrigin, [](bool) { });
            }
            return;
        }
        fetchScriptInClient(URL{key.url}, object, WorkerOptions{options},
                            [this, key, identifier = worker.identifier](
                                WorkerFetchResult &&result, WorkerInitializationData &&data) {
                                fetched(key, identifier, WTF::move(result), WTF::move(data));
                            });
    }

    void sharedWorkerObjectIsGoingAway(const SharedWorkerKey &key,
                                       SharedWorkerObjectIdentifier object) final {
        auto entry = workers.find(key);
        if (entry == workers.end()) return;
        auto &worker = *entry->value;
        bool wasSuspended = worker.allSuspended();
        worker.objects.removeFirstMatching([&](auto &item) { return item.first == object; });
        worker.suspended.remove(object);
        if (!worker.objects.isEmpty()) {
            if (worker.running && !wasSuspended && worker.allSuspended())
                context().suspendSharedWorker(worker.identifier);
            return;
        }
        auto identifier = worker.identifier;
        bool running = worker.running;
        workers.remove(entry);
        if (running) context().terminateSharedWorker(identifier);
    }

    void suspendForBackForwardCache(const SharedWorkerKey &key,
                                    SharedWorkerObjectIdentifier object) final {
        auto entry = workers.find(key);
        if (entry == workers.end()) return;
        auto &worker = *entry->value;
        if (!worker.objects.containsIf([&](auto &item) { return item.first == object; })) return;
        worker.suspended.add(object);
        if (worker.running && worker.allSuspended())
            context().suspendSharedWorker(worker.identifier);
    }

    void resumeForBackForwardCache(const SharedWorkerKey &key,
                                   SharedWorkerObjectIdentifier object) final {
        auto entry = workers.find(key);
        if (entry == workers.end()) return;
        auto &worker = *entry->value;
        bool wasSuspended = worker.allSuspended();
        if (!worker.suspended.remove(object)) return;
        if (worker.running && wasSuspended) context().resumeSharedWorker(worker.identifier);
    }

    void postError(SharedWorkerIdentifier identifier, const String &message, int line, int column,
                   const String &sourceURL, bool isErrorEvent) {
        for (auto &entry : workers) {
            if (entry.value->identifier != identifier) continue;
            auto objects = entry.value->objects;
            for (auto &[object, port] : objects)
                postErrorToWorkerObject(object, message, line, column, sourceURL, isErrorEvent);
            return;
        }
    }

    // It closed itself, or its last object went.
    void terminated(SharedWorkerIdentifier identifier) {
        workers.removeIf([&](auto &entry) { return entry.value->identifier == identifier; });
    }

private:
    void fetched(const SharedWorkerKey &key, SharedWorkerIdentifier identifier,
                 WorkerFetchResult &&result, WorkerInitializationData &&data) {
        auto entry = workers.find(key);
        if (entry == workers.end() || entry->value->identifier != identifier) return;
        // Without room for its threads, it starts once other workers or media end, as if its script
        // took longer to load.
        if (result.error.isNull() && !hasThreadsForWorker()) {
            RunLoop::mainSingleton().dispatchAfter(
                100_ms, [this, key, identifier, result = WTF::move(result),
                         data = WTF::move(data)]() mutable {
                    fetched(key, identifier, WTF::move(result), WTF::move(data));
                });
            return;
        }
        auto objects = entry->value->objects;
        for (auto &[object, port] : objects)
            notifyWorkerObjectOfLoadCompletion(object, result.error);
        // Re-lookup after callbacks: page scripts may add or remove workers.
        entry = workers.find(key);
        if (entry == workers.end() || entry->value->identifier != identifier) return;
        if (!result.error.isNull()) {
            workers.remove(entry);
            return;
        }
        launch(key, *entry->value, WTF::move(result), WTF::move(data));
    }

    // As WebKit's WebSharedWorkerContextManagerConnection::launchSharedWorker.
    void launch(const SharedWorkerKey &key, Worker &worker, WorkerFetchResult &&result,
                WorkerInitializationData &&data) {
        Ref page = createWorkerPage();
        if (!data.clientIdentifier)
            data.clientIdentifier = ScriptExecutionContextIdentifier::generate();
        page->setupForRemoteWorker(result.responseURL, key.origin.topOrigin, result.referrerPolicy,
                                   data.advancedPrivacyProtections);
        SharedWorkerContextManager::singleton().registerSharedWorkerThread(
            SharedWorkerThreadProxy::create(WTF::move(page), worker.identifier, key.origin,
                                            WTF::move(result), WorkerOptions{worker.options},
                                            WTF::move(data), cacheStorageProvider()));
        worker.running = true;
        for (auto &[object, port] : worker.objects)
            context().postConnectEvent(worker.identifier, TransferredMessagePort{port},
                                       key.origin.clientOrigin, [](bool) { });
        if (worker.allSuspended()) context().suspendSharedWorker(worker.identifier);
    }

    HashMap<SharedWorkerKey, std::unique_ptr<Worker>> workers;
};

void Context::postErrorToWorkerObject(SharedWorkerIdentifier identifier, const String &message,
                                      int line, int column, const String &sourceURL,
                                      bool isErrorEvent) {
    Workers::singleton().postError(identifier, message, line, column, sourceURL, isErrorEvent);
}

void Context::sharedWorkerTerminated(SharedWorkerIdentifier identifier) {
    Workers::singleton().terminated(identifier);
}

class Provider final : public SharedWorkerProvider {
    SharedWorkerObjectConnection *sharedWorkerConnection() final { return &Workers::singleton(); }
};

// The process's channels by origin, partition included, and name, in the
// order they were made, which is the order a message reaches them.
class Channels final : public BroadcastChannelRegistry {
    using Named = HashMap<String, Vector<BroadcastChannelIdentifier>>;
    HashMap<PartitionedSecurityOrigin, Named> channels;

    Vector<BroadcastChannelIdentifier> *find(const PartitionedSecurityOrigin &origin,
                                             const String &name) {
        auto named = channels.find(origin);
        if (named == channels.end()) return nullptr;
        auto found = named->value.find(name);
        return found == named->value.end() ? nullptr : &found->value;
    }

public:
    void registerChannel(const PartitionedSecurityOrigin &origin, const String &name,
                         BroadcastChannelIdentifier channel) final {
        channels.ensure(origin, [] { return Named(); })
            .iterator->value.ensure(name, [] { return Vector<BroadcastChannelIdentifier>(); })
            .iterator->value.append(channel);
    }

    void unregisterChannel(const PartitionedSecurityOrigin &origin, const String &name,
                           BroadcastChannelIdentifier channel) final {
        auto *list = find(origin, name);
        if (!list) return;
        list->removeFirst(channel);
        if (!list->isEmpty()) return;
        auto named = channels.find(origin);
        named->value.remove(name);
        if (named->value.isEmpty()) channels.remove(named);
    }

    // Each channel's thread takes the message in a task of its own; the
    // sender's blobs are kept until all have.
    void postMessage(const PartitionedSecurityOrigin &origin, const String &name,
                     BroadcastChannelIdentifier source, Ref<SerializedScriptValue> &&message,
                     CompletionHandler<void()> &&done) final {
        auto aggregator = CallbackAggregator::create(WTF::move(done));
        if (auto *list = find(origin, name))
            for (auto channel : *list)
                if (channel != source)
                    BroadcastChannel::dispatchMessageTo(channel, message.copyRef(),
                                                        [aggregator] {});
    }
};

} // namespace

void configureChannels(PageConfiguration &configuration) {
    static NeverDestroyed<Ref<Channels>> channels(adoptRef(*new Channels));
    configuration.broadcastChannelRegistry = channels.get();
}

Ref<Page> createWorkerPage() {
    auto configuration = pageConfigurationWithEmptyClients(PageIdentifier::generate(),
                                                           PAL::SessionID::defaultSessionID());
    configureWorkerNavigation(configuration);
    configureNetwork(configuration);
    configureStorage(configuration);
    configureChannels(configuration);
    Ref page = Page::create(WTF::move(configuration));
    applySettings(page->settings());
    // A shared worker's notifications go through its page's document.
    provideNotifications(page.get());
    return page;
}

void installSharedWorkers() {
    static NeverDestroyed<Provider> provider;
    SharedWorkerProvider::setSharedProvider(provider.get());
    SharedWorkerContextManager::singleton().setConnection(
        RefPtr<SharedWorkerContextManager::Connection>{&context()});
}

} // namespace SOS2
