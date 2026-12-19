/*
 * Copyright (C) 2026 Apple Inc. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. AND ITS CONTRIBUTORS ``AS IS''
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL APPLE INC. OR ITS CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF
 * THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
// SOS2 platform adapter: private writable sites and native HTTP(S) transport.
// Derived from WebKit's platform adapter scaffolding.

#include <WebCore/BlobRegistry.h>
#include <WebCore/CachedResource.h>
#include <WebCore/CachedResourceHandle.h>
#include <WebCore/CrossOriginAccessControl.h>
#include <WebCore/Document.h>
#include <WebCore/DocumentLoader.h>
#include <WebCore/FrameDestructionObserverInlines.h>
#include <WebCore/LocalFrame.h>
#include <WebCore/LocalFrameInlines.h>
#include <WebCore/Color.h>
#include <WebCore/DataURLDecoder.h>
#include <WebCore/LoaderStrategy.h>
#include <WebCore/AudioDestination.h>
#include <WebCore/MediaStrategy.h>
#include <WebCore/PasteboardItemInfo.h>
#include <WebCore/PasteboardStrategy.h>
#include <WebCore/PermissionController.h>
#include <WebCore/PlatformStrategies.h>
#include <WebCore/ResourceError.h>
#include <WebCore/ResourceHandle.h>
#include <WebCore/ResourceResponse.h>
#include <WebCore/SecurityOrigin.h>
#include <WebCore/SubresourceLoader.h>
#include <WebCore/BlobRegistryImpl.h>
#include <WebCore/PolicyContainer.h>
#include <WebCore/SharedBuffer.h>
#include <WebCore/NetworkStateNotifier.h>
#include <mutex>
#include <algorithm>
#include <vector>
#include <wtf/RunLoop.h>
#include "web_browser.h"
#include "web_content.h"
#include "web_network.h"
#include "web_notifications.h"
#include "web_serviceworkers.h"
#include <wtf/URL.h>
#include <wtf/text/WTFString.h>
#include <sos2.h>

namespace SOS2 {

using namespace WebCore;

ResourceError blockedError(const URL &url) {
    return {"SOS2"_s, 4, url, "The address is blocked"_s};
}

bool isBlockedError(const ResourceError &error) {
    return error.domain() == "SOS2"_s && error.errorCode() == 4;
}

namespace {

// WebCore keeps its normal resource, CORS, CSP, decoding and cancellation paths.
// Network requests use ResourceHandle so normal redirects and policy callbacks run.
class LocalLoaderStrategy final : public LoaderStrategy {
    static ResourceError unavailable() {
        return {"SOS2"_s, 1, URL(), "External resource loading is not available"_s};
    }

    std::vector<RefPtr<SubresourceLoader>> pending;
    bool suspended = false;

    void serve(RefPtr<SubresourceLoader> loader) {
        auto at = std::find(pending.begin(), pending.end(), loader);
        if (at == pending.end()) return;
        if (loader->reachedTerminalState()) {
            pending.erase(at);
            return;
        }
        if (suspended || loader->defersLoading()) return;
        pending.erase(at);
        // A service worker of the page's may answer it instead
        // (web_serviceworkers.cpp), which loads it here if it does not.
        if (!fetchThroughServiceWorker(*loader, [this, loader] { load(*loader); })) load(*loader);
    }

    void load(SubresourceLoader &loader) {
        if (loader.request().url().protocolIsData() || !isLocalURL(loader.request().url())) {
            // Use WebKit's data-URL parser and loader, including its MIME checks.
            loader.start();
            return;
        }
        ResourceResponse response;
        Vector<uint8_t> bytes;
        auto error = readLocalResource(loader.request(), response, bytes);
        if (!error.isNull()) {
            loader.didFail(error);
            return;
        }
        loader.deliverResponseAndData(WTF::move(response), SharedBuffer::create(WTF::move(bytes)));
    }

    void schedule(RefPtr<SubresourceLoader> loader) {
        RunLoop::mainSingleton().dispatch(
            [this, loader = WTF::move(loader)]() mutable { serve(WTF::move(loader)); });
    }

public:
    void loadResource(LocalFrame &frame, CachedResource &resource, ResourceRequest &&request,
                      const ResourceLoaderOptions &options,
                      CompletionHandler<void(RefPtr<SubresourceLoader> &&)> &&completion) final {
        // blob: URLs are served by BlobRegistryImpl's ResourceHandle through
        // loader->start(); without them Blob reads and object URLs fail.
        auto &url = request.url();
        if (pending.size() >= 256 ||
            (!url.protocolIsData() && !url.protocolIsBlob() && !url.protocolIsInHTTPFamily()) ||
            url.string().length() > 12 * 1024 * 1024) {
            completion(nullptr);
            return;
        }
        // A CORS request that names an origin names the one its checks are
        // made for, as WebKit's network process names it (NetworkLoadChecker):
        // WebCore's header has its referrer's, "null" in an about:blank frame.
        if (options.mode == FetchOptions::Mode::Cors && !request.httpOrigin().isEmpty())
            if (RefPtr origin = resource.origin()) request.setHTTPOrigin(origin->toString());
        auto start =
            [this, frame = Ref{frame}, resource = CachedResourceHandle<CachedResource>{resource},
             options](ResourceRequest &&request,
                      CompletionHandler<void(RefPtr<SubresourceLoader> &&)> &&completion) mutable {
                SubresourceLoader::create(
                    frame, *resource, WTF::move(request), options,
                    [this, keepAlive = options.keepAlive, completion = WTF::move(completion)](
                        RefPtr<SubresourceLoader> &&loader) mutable {
                        RefPtr retained = loader;
                        if (retained) pending.push_back(retained);
                        // Its request still goes out if it is cancelled first
                        // (web_network.cpp).
                        if (retained && keepAlive) trackKeepalive(*retained);
                        completion(WTF::move(loader));
                        if (retained) schedule(WTF::move(retained));
                    });
            };
        // A beacon or ping in CORS mode (a type or report a form could not
        // send) to another origin goes after a preflight unless it is a simple
        // request, as WebKit's network process sends it for its ping loads
        // (web_network.cpp); with no origin to send it for, it is not sent.
        if (CachedResource::shouldUsePingLoad(resource.type()) &&
            options.mode == FetchOptions::Mode::Cors) {
            RefPtr origin = resource.origin();
            RefPtr document = frame.document();
            if (!origin || !document) {
                completion(nullptr);
                return;
            }
            // The headers the page set, not those WebCore adds (Origin,
            // Referer), as WebKit's network process asks for them.
            auto &headers = resource.originalRequest()
                                ? resource.originalRequest()->httpHeaderFields()
                                : request.httpHeaderFields();
            if (!SecurityOrigin::create(url)->isSameOriginAs(*origin) &&
                !isSimpleCrossOriginAccessRequest(request.httpMethod(), headers)) {
                auto policy = options.credentials == FetchOptions::Credentials::Include
                                  ? StoredCredentialsPolicy::Use
                                  : StoredCredentialsPolicy::DoNotUse;
                auto csp = options.keepAlive ? snapshotCSP(document.get()) : nullptr;
                preflight(request, headers, *origin, document->topOrigin(), policy,
                          [start = WTF::move(start), request, options, origin, csp = WTF::move(csp),
                           documentLoader = SingleThreadWeakPtr{document->loader()},
                           completion = WTF::move(completion)](bool allowed) mutable {
                              // A keepalive request whose page went meanwhile
                              // (an iframe removed after its beacon) goes out
                              // all the same, as it would have once started.
                              RefPtr loader = documentLoader.get();
                              bool gone = !loader || !loader->frame() || loader->isStopping();
                              if (allowed && gone && options.keepAlive)
                                  sendKeptAlive(request, options, *origin, WTF::move(csp));
                              if (allowed && !gone) start(WTF::move(request), WTF::move(completion));
                              else completion(nullptr);
                          });
                return;
            }
        }
        start(WTF::move(request), WTF::move(completion));
    }

    // Read as serve() reads them: data: URLs and the browser's own pages
    // here, blob: URLs from the page's blobs, the rest from the network
    // (web_network.cpp), which leaves cookies to the request.
    void loadResourceSynchronously(FrameLoader &frameLoader, ResourceLoaderIdentifier,
                                   const ResourceRequest &request,
                                   ClientCredentialPolicy credentialPolicy,
                                   const FetchOptions &options,
                                   const HTTPHeaderMap &originalHeaders, ResourceError &error,
                                   ResourceResponse &response, Vector<uint8_t> &data) final {
        auto &url = request.url();
        if (url.protocolIsData()) {
            auto result = DataURLDecoder::decode(url);
            if (!result) {
                error = {"SOS2"_s, 1, url, "Invalid data URL"_s};
                return;
            }
            response = ResourceResponse::dataURLResponse(url, *result);
            data = WTF::move(result->data);
        } else if (isLocalURL(url)) error = readLocalResource(request, response, data);
        else if (!url.protocolIsInHTTPFamily())
            ResourceHandle::loadResourceSynchronously(
                nullptr, request, StoredCredentialsPolicy::Use, nullptr, error, response, data);
        else
            SOS2::loadResourceSynchronously(frameLoader, request, credentialPolicy, options,
                                            originalHeaders, error, response, data);
    }

    void pageLoadCompleted(Page &) final { }

    void browsingContextRemoved(LocalFrame &) final { }

    void remove(ResourceLoader *loader) final {
        auto at = std::find_if(pending.begin(), pending.end(),
                               [loader](auto &item) { return item.get() == loader; });
        if (at != pending.end()) {
            // A keepalive request cancelled before it started (a beacon
            // sent as its frame goes) goes out all the same (web_network.cpp).
            sendIfKeptAlive(*loader);
            pending.erase(at);
        }
        if (loader) cancelServiceWorkerFetch(*loader);
    }

    void setDefersLoading(ResourceLoader &loader, bool defers) final {
        if (defers) return;
        // What its service worker answered meanwhile goes on.
        resumeServiceWorkerFetch(loader);
        for (auto &item : pending)
            if (item.get() == &loader) {
                schedule(item);
                break;
            }
    }

    void crossOriginRedirectReceived(ResourceLoader *, const URL &) final { }

    void servePendingRequests(ResourceLoadPriority) final {
        for (auto &item : pending) schedule(item);
    }

    void suspendPendingRequests() final { suspended = true; }

    void resumePendingRequests() final {
        suspended = false;
        servePendingRequests(ResourceLoadPriority::Low);
    }

    // Beacons, <a ping> and violation reports load as other keepalive
    // requests do, as in WebKit's own web process: through loadResource.
    bool usePingLoad() const final { return false; }

    void startPingLoad(LocalFrame &, ResourceRequest &, const HTTPHeaderMap &, const FetchOptions &,
                       ContentSecurityPolicyImposition,
                       PingLoadCompletionHandler &&completion) final {
        if (completion) completion(unavailable(), {});
    }

    void preconnectTo(FrameLoader &, ResourceRequest &&, StoredCredentialsPolicy,
                      ShouldPreconnectAsFirstParty,
                      PreconnectCompletionHandler &&completion) final {
        if (completion) completion(unavailable());
    }

    void setCaptureExtraNetworkLoadMetricsEnabled(bool) final { }

    bool isOnLine() const final {
        user_net_info info{};
        return !sos2_net_info(&info) && (info.flags & USER_NET_ADDRESS);
    }

    void addOnlineStateChangeListener(Function<void(bool)> &&listener) final {
        NetworkStateNotifier::singleton().addListener(WTF::move(listener));
    }

    void isResourceLoadFinished(CachedResource &,
                                CompletionHandler<void(bool)> &&completion) final {
        completion(true);
    }

    ResourceError cancelledError(const ResourceRequest &request) const final {
        return {"SOS2"_s, 3, request.url(), "Load cancelled"_s, ResourceError::Type::Cancellation};
    }

    ResourceError blockedError(const ResourceRequest &request) const final {
        return SOS2::blockedError(request.url());
    }

    ResourceError blockedByContentBlockerError(const ResourceRequest &) const final {
        return unavailable();
    }

    ResourceError cannotShowURLError(const ResourceRequest &) const final { return unavailable(); }

    ResourceError interruptedForPolicyChangeError(const ResourceRequest &request) const final {
        return cancelledError(request);
    }

    ResourceError cannotShowMIMETypeError(const ResourceResponse &) const final {
        return unavailable();
    }

    ResourceError fileDoesNotExistError(const ResourceResponse &) const final {
        return unavailable();
    }

    ResourceError httpsUpgradeRedirectLoopError(const ResourceRequest &) const final {
        return unavailable();
    }

    ResourceError httpNavigationWithHTTPSOnlyError(const ResourceRequest &) const final {
        return unavailable();
    }

    // DocumentLoader takes any other error of a main load's request as no
    // resource at all, and shows an empty document.
    bool isBlockedError(const ResourceError &error) const final {
        return SOS2::isBlockedError(error);
    }

    // The plain unavailable error, which a failed main load reports as any
    // other failure.
    bool isHttpNavigationWithHTTPSOnlyError(const ResourceError &) const final { return false; }

    ResourceError pluginWillHandleLoadError(const ResourceResponse &) const final {
        return unavailable();
    }
};

class LocalPasteboardStrategy final : public PasteboardStrategy {
public:
    String readStringFromPasteboard(size_t, const String &, const String &,
                                    const PasteboardContext *) final {
        return {};
    }

    RefPtr<SharedBuffer> readBufferFromPasteboard(std::optional<size_t>, const String &,
                                                  const String &, const PasteboardContext *) final {
        return nullptr;
    }

    URL readURLFromPasteboard(size_t, const String &, String &, const PasteboardContext *) final {
        return {};
    }

    std::optional<PasteboardItemInfo> informationForItemAtIndex(size_t, const String &, int64_t,
                                                                const PasteboardContext *) final {
        return std::nullopt;
    }

    std::optional<Vector<PasteboardItemInfo>>
    allPasteboardItemInfo(const String &, int64_t, const PasteboardContext *) final {
        return std::nullopt;
    }

    int getPasteboardItemsCount(const String &, const PasteboardContext *) final { return 0; }

    Vector<String> typesSafeForDOMToReadAndWrite(const String &, const String &,
                                                 const PasteboardContext *) final {
        return {};
    }

    int64_t writeCustomData(const Vector<PasteboardCustomData> &, const String &,
                            const PasteboardContext *) final {
        return 0;
    }

    bool containsStringSafeForDOMToReadForType(const String &, const String &,
                                               const PasteboardContext *) final {
        return false;
    }
};

class LocalBlobRegistry final : public BlobRegistry {
    BlobRegistryImpl registry;

public:
    void registerInternalFileBlobURL(const URL &u, Ref<BlobDataFileReference> &&f, const String &,
                                     const String &type) final {
        registry.registerInternalFileBlobURL(u, WTF::move(f), type);
    }

    void registerInternalBlobURL(const URL &u, Vector<BlobPart> &&data, const String &type) final {
        registry.registerInternalBlobURL(u, WTF::move(data), type);
    }

    void registerBlobURL(const URL &u, const URL &source, const PolicyContainer &policy,
                         const std::optional<SecurityOriginData> &origin) final {
        registry.registerBlobURL(u, source, policy, origin);
    }

    void registerInternalBlobURLOptionallyFileBacked(const URL &u, const URL &source,
                                                     RefPtr<BlobDataFileReference> &&f,
                                                     const String &type) final {
        registry.registerInternalBlobURLOptionallyFileBacked(u, source, WTF::move(f), type,
                                                             PolicyContainer());
    }

    void registerInternalBlobURLForSlice(const URL &u, const URL &source, long long start,
                                         long long end, const String &type) final {
        registry.registerInternalBlobURLForSlice(u, source, start, end, type);
    }

    void unregisterBlobURL(const URL &u, const std::optional<SecurityOriginData> &origin) final {
        registry.unregisterBlobURL(u, origin);
    }

    void registerBlobURLHandle(const URL &u,
                               const std::optional<SecurityOriginData> &origin) final {
        registry.registerBlobURLHandle(u, origin);
    }

    void unregisterBlobURLHandle(const URL &u,
                                 const std::optional<SecurityOriginData> &origin) final {
        registry.unregisterBlobURLHandle(u, origin);
    }

    String blobType(const URL &u) final { return registry.blobType(u); }

    unsigned long long blobSize(const URL &u) final { return registry.blobSize(u); }

    void writeBlobsToTemporaryFilesForIndexedDB(
        const Vector<String> &urls, CompletionHandler<void(Vector<String> &&)> &&completion) final {
        registry.writeBlobsToTemporaryFilesForIndexedDB(urls, WTF::move(completion));
    }

    BlobRegistryImpl *blobRegistryImpl() final { return &registry; }
};

class LocalMediaStrategy final : public MediaStrategy {
public:
    // Web Audio plays through the engine's SYS_AUDIO destination
    // (WebCore/platform/audio/sos2).
    Ref<AudioDestination>
    createAudioDestination(const AudioDestinationCreationOptions &options) final {
        return AudioDestination::create(options);
    }
};

class LocalPlatformStrategies final : public PlatformStrategies {
private:
    LoaderStrategy *createLoaderStrategy() final { return new LocalLoaderStrategy; }

    PasteboardStrategy *createPasteboardStrategy() final { return new LocalPasteboardStrategy; }

    MediaStrategy *createMediaStrategy() final { return new LocalMediaStrategy; }

    BlobRegistry *createBlobRegistry() final { return new LocalBlobRegistry; }
};

} // anonymous namespace

void installPlatformStrategies() {
    static std::once_flag onceFlag;
    std::call_once(onceFlag, [] {
        setPlatformStrategies(new LocalPlatformStrategies);
        PermissionController::setSharedController(permissionController());
    });
}

} // namespace SOS2
