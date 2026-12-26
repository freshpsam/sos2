#include "config.h"
// The files of the service workers' registrations (service_workers.cpp).
//
// The pages of every process share the registrations: each is a file,
// /data/serviceworkers/<top origin>/<scope>, holding what its newest
// installed worker needs to run again (scope, script URL, policies, routes)
// and its scripts, written whole and renamed into place as the worker
// installs, which the server takes for active when it reads it, after its
// activate event if no process has run that yet (<scope>.active). A process
// reads an origin's files when one of its pages first looks for a
// registration there, and again, for files it has not seen, whenever a page
// looks again or navigates, so that a worker installed by one page controls
// the next page, in another process. Each process runs its own copy of a
// worker; a registration that another process updates or removes keeps its
// old state here until this process updates it itself.
#include "service_workers_internal.h"
#include "browser/storage/files.h"
#include "browser/storage/origin_storage.h"
#include "browser/storage/storage.h"
#include <WebCore/ContentSecurityPolicyResponseHeaders.h>
#include <WebCore/CrossOriginEmbedderPolicy.h>
#include <WebCore/SWServerRegistration.h>
#include <WebCore/SWServerWorker.h>
#include <WebCore/ServiceWorkerContextData.h>
#include <WebCore/ServiceWorkerRoute.h>
#include <WebCore/SharedBuffer.h>
#include <WebCore/WebCorePersistentCoders.h>
#include <wtf/CryptographicallyRandomNumber.h>
#include <wtf/HashMap.h>
#include <wtf/persistence/PersistentCoders.h>
#include <wtf/persistence/PersistentDecoder.h>
#include <wtf/persistence/PersistentEncoder.h>
#include <fcntl.h>
#include <set>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace SOS2 {
using namespace WebCore;

namespace {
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
    void refresh(const SecurityOriginData &topOrigin) {
        if (topOrigin.isNull() || topOrigin.isOpaque() ||
            !swServer->isImportCompletedForOrigin(topOrigin))
            return;
        for (auto &path : paths(topOrigin)) {
            if (seen.contains(path)) continue;
            auto data = read(path, topOrigin);
            if (!data) continue;
            if (swServer->getRegistration(data->registration.key)) {
                versions.remove(data->serviceWorkerIdentifier);
                waiting.remove(data->serviceWorkerIdentifier);
            } else add(WTF::move(*data));
        }
    }

    void activated(const SWServerWorker &worker) {
        if (auto version = waiting.takeOptional(worker.identifier()))
            replaceFile(activatedPath(recordPath(worker.registrationKey())), asByteSpan(*version));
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
        for (auto &path : paths(topOrigin))
            if (auto data = read(path, topOrigin)) add(WTF::move(*data));
        done(Vector<ServiceWorkerContextData>{});
    }

    // Gives the server a registration read from its file. It takes the worker
    // for activated; one that no process has activated yet waits, and as none
    // here uses the registration yet its activation starts at once, before
    // any fetch goes to it (SWServerJobQueue::didFinishInstall).
    void add(ServiceWorkerContextData &&data) {
        auto identifier = data.serviceWorkerIdentifier;
        swServer->addRegistrationFromStore(WTF::move(data), [] { });
        RefPtr worker = waiting.contains(identifier) ? swServer->workerByID(identifier) : nullptr;
        RefPtr registration = worker ? worker->registration() : nullptr;
        if (!registration) return;
        registration->updateRegistrationState(ServiceWorkerRegistrationState::Waiting,
                                              worker.get());
        registration->updateRegistrationState(ServiceWorkerRegistrationState::Active, nullptr);
        registration->updateWorkerState(*worker, ServiceWorkerState::Installed);
        registration->tryActivate();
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
        makeDirectory(registrationRoot);
        makeDirectory(originDirectory(key.topOrigin()));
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
            !OriginStorage::allowBytes(treeBytes(originDirectory(key.topOrigin())), delta))
            return;
        if (!replaceFile(path, encoder.span())) return;
        if (kept) versions.set(data.serviceWorkerIdentifier, version);
        waiting.set(data.serviceWorkerIdentifier, version);
        if (RefPtr worker = swServer->workerByID(data.serviceWorkerIdentifier);
            worker && worker->state() == ServiceWorkerState::Activated)
            activated(*worker);
    }

    void removeRegistration(const ServiceWorkerRegistrationKey &key) final {
        dropNotifications(key.scope());
        auto path = recordPath(key);
        seen.erase(path);
        ::unlink(path.c_str());
        ::unlink(activatedPath(path).c_str());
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
        if (version != known) {
            scripts = {worker, ScriptBuffer(SharedBuffer::create()), {}};
            waiting.remove(worker);
        }
        done(WTF::move(scripts));
    }

    std::vector<std::string> paths(const SecurityOriginData &topOrigin) {
        std::vector<std::string> result;
        auto directory = originDirectory(topOrigin);
        // Not an activated worker's mark nor a file being written.
        for (auto &name : names(directory))
            if (!name.contains('.')) result.push_back(directory + '/' + name);
        return result;
    }

    // Holds the version of the registration's file whose worker had its
    // activate event.
    static std::string activatedPath(const std::string &path) { return path + ".active"; }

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
        if (data) {
            versions.set(data->serviceWorkerIdentifier, version);
            auto activated = readFile(activatedPath(path));
            if (!activated || !equalSpans(activated->span(), asByteSpan(version)))
                waiting.set(data->serviceWorkerIdentifier, version);
        }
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
        if (!next(decoder, version, keyString, scopeURL, lastUpdateTime, updateViaCache, scriptURL,
                  workerType, contentSecurityPolicy, crossOriginEmbedderPolicy, referrerPolicy,
                  navigationPreloadState, routes, count))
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
            if (!next(decoder, url, responseURL, mimeType)) return std::nullopt;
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
        return ServiceWorkerContextData{std::nullopt,
                                        WTF::move(registrationData),
                                        worker,
                                        ScriptBuffer(),
                                        CertificateInfo{},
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
    // And that of each worker, read or stored, whose activate event has not run.
    HashMap<ServiceWorkerIdentifier, uint64_t> waiting;
};

Store *registrationStore; // made with the server
}

Ref<SWRegistrationStore> makeRegistrationStore() {
    Ref store = adoptRef(*new Store);
    registrationStore = store.ptr();
    return store;
}

void refreshRegistrations(const SecurityOriginData &topOrigin) {
    registrationStore->refresh(topOrigin);
}

void workerActivated(const SWServerWorker &worker) { registrationStore->activated(worker); }
}
